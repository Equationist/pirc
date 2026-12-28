/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "lower/lower.h"
#include "target/target.h"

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
    PirValueId val_id2;
    uint32_t   hash;
    uint32_t   prev;
} GvnEntry;

typedef PIR_VEC(GvnEntry) GvnEntryVec;

typedef struct {
    int64_t  slo;
    int64_t  shi;
    uint8_t  bits;
    bool     valid;
} GvnRange;

typedef struct {
    PirValueId val;
    GvnRange   prev;
} GvnRangeUndo;

typedef PIR_VEC(GvnRangeUndo) GvnRangeUndoVec;

typedef enum {
    GVN_REL_LE_S = 0, /* lhs <=_s rhs */
    GVN_REL_LT_S,     /* lhs <_s  rhs */
    GVN_REL_LE_U,     /* lhs <=_u rhs */
    GVN_REL_LT_U,     /* lhs <_u  rhs */
    GVN_REL_EQ,       /* lhs ==   rhs */
    GVN_REL_NE        /* lhs !=   rhs */
} GvnRelKind;

typedef struct {
    PirValueId lhs;
    PirValueId rhs;
    uint8_t    bits;
    uint8_t    kind;
} GvnSymRel;

typedef PIR_VEC(GvnSymRel) GvnSymRelVec;

typedef struct {
    PirValueId hi;
    PirValueId lo;
    uint64_t   min_gap;     /* proven hi - lo >= min_gap in Z (>= 1) */
    uint8_t    bits;
    bool       is_unsigned;
} GvnSymDiff;

typedef PIR_VEC(GvnSymDiff) GvnSymDiffVec;

typedef struct {
    PirInstId  alloca_iid;
    int64_t    offset;
    uint32_t   size;
    uint32_t   align;
    PirType    ty;
    PirBlockId store_blk;
    PirOperand store_val;
} GvnDomFieldStore;

typedef struct {
    PirOperand ptr;
    PirPtrInfo ptr_info;
    PirValueId val;
    PirType    ty;
    uint32_t   size;
    uint32_t   align;
    uint8_t    tbaa;
} GvnActiveLoad;

typedef struct {
    PirOperand ptr;
    PirPtrInfo ptr_info;
    PirOperand val;
    PirType    ty;
    uint32_t   size;
    uint32_t   align;
    uint8_t    tbaa;
} GvnActiveStore;

typedef PIR_VEC(GvnActiveLoad)  GvnActiveLoadVec;
typedef PIR_VEC(GvnActiveStore) GvnActiveStoreVec;

typedef struct {
    uint32_t      idx;
    uint32_t      prev_len;
    GvnActiveLoad prev;
} GvnMemLoadUndo;

typedef struct {
    uint32_t       idx;
    uint32_t       prev_len;
    GvnActiveStore prev;
} GvnMemStoreUndo;

typedef PIR_VEC(GvnMemLoadUndo)  GvnMemLoadUndoVec;
typedef PIR_VEC(GvnMemStoreUndo) GvnMemStoreUndoVec;

typedef struct {
    PirModule           *mod;
    PirFunction         *fn;
    const PirTargetSpec *target;
    const PirCfg        *cfg;
    const PirDom        *dom;
    PirValueId          *alias;
    ConstVal            *consts;
    GvnRange            *ranges;
    GvnRangeUndoVec      range_undo;
    GvnSymRelVec         sym_rels;
    GvnSymDiffVec        sym_diffs;
    bool                *nonnull;
    PirValueIdVec        nonnull_undo;
    uint32_t             nvals;
    GvnEntryVec          table;
    uint32_t            *buckets;
    uint32_t             bucket_cap;
    bool                *val_non_addr_use;
    uint32_t            *use_counts;
    uint32_t            *blk_ldepth;
    bool                *non_cap;
    uint32_t             non_cap_cap;
    int32_t             *alloca_val_map;
    GvnRange            *alloca_ranges;
    uint32_t             alloca_range_cnt;
    GvnDomFieldStore    *dom_field_stores;
    uint32_t             dom_field_store_cnt;
    GvnActiveLoadVec     mem_loads;
    GvnActiveStoreVec    mem_stores;
    GvnMemLoadUndoVec    mem_load_undo;
    GvnMemStoreUndoVec   mem_store_undo;
    bool                *blk_has_mem_barrier;
    uint32_t            *blk_store_off;
    uint32_t            *blk_store_cnt;
    PirInstIdVec         blk_store_iids;
    uint32_t             init_nvals;
    bool                 aggressive;
    bool                 o3;
    bool                 lower_divrem;
    bool                 reassoc_ptr64;
    bool                 has_dbg;
    bool                 changed;
} GvnCtx;

static uint32_t gvn_mix(uint32_t h, uint64_t v) {
    h ^= (uint32_t)v;
    h *= 0x85ebca6bu;
    h ^= (uint32_t)(v >> 32u);
    h *= 0xc2b2ae35u;
    return h ^ (h >> 16u);
}

static uint32_t gvn_canon_flags(const PirInst *ins) {
    uint32_t f = ins->flags;
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) {
        /* Dominated CSE does not speculate: default/[unsafe_s]/[unsafe_u]
         * agree on all non-UB executions. */
        f &= ~(uint32_t)(PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U);
    }
    return f;
}

static uint32_t gvn_hash_inst(const PirInst *ins, const PirOperand *canon) {
    uint32_t h = 2166136261u;
    h = gvn_mix(h, (uint64_t)ins->op);
    h = gvn_mix(h, (uint64_t)ins->ty.kind);
    h = gvn_mix(h, (uint64_t)ins->ty.u.agg_id);
    h = gvn_mix(h, (uint64_t)gvn_canon_flags(ins));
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
                h = gvn_mix(h, pir_imm_float_bits(op));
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

static bool get_int_const_ex(const GvnCtx *ctx, PirOperand op, uint32_t bits,
                             bool allow_ranges, uint64_t *out) {
    uint64_t raw = 0u;
    if (op.kind == PIR_OPER_IMM_INT) {
        raw = op.u.imm_int.is_negative ? (0u - op.u.imm_int.lo) : op.u.imm_int.lo;
    } else if (op.kind == PIR_OPER_VAL && op.u.val < ctx->nvals && ctx->consts[op.u.val].is_int) {
        raw = ctx->consts[op.u.val].bits;
    } else if (allow_ranges && op.kind == PIR_OPER_VAL && op.u.val < ctx->nvals &&
               ctx->ranges && ctx->ranges[op.u.val].valid &&
               ctx->ranges[op.u.val].bits == bits &&
               ctx->ranges[op.u.val].slo == ctx->ranges[op.u.val].shi) {
        raw = (uint64_t)ctx->ranges[op.u.val].slo;
    } else {
        return false;
    }
    *out = raw & pir_mask_bits(bits);
    return true;
}

static bool get_int_const(const GvnCtx *ctx, PirOperand op, uint32_t bits, uint64_t *out) {
    return get_int_const_ex(ctx, op, bits, true, out);
}

static int64_t gvn_smin(uint32_t bits) {
    return (bits >= 64u) ? INT64_MIN : -(int64_t)(UINT64_C(1) << (bits - 1u));
}

static int64_t gvn_smax(uint32_t bits) {
    return (bits >= 64u) ? INT64_MAX : (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
}

static bool gvn_safe_add_i64(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    *out = a + b;
    return true;
}

static bool gvn_safe_sub_i64(int64_t a, int64_t b, int64_t *out) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    *out = a - b;
    return true;
}

static uint64_t gvn_isqrt_u64(uint64_t n) {
    uint64_t lo = 0u, hi = UINT64_C(4294967295);
    while (lo < hi) {
        uint64_t mid = lo + ((hi - lo + 1u) >> 1u);
        if (mid * mid <= n) lo = mid;
        else hi = mid - 1u;
    }
    return lo;
}

static int64_t gvn_sar_i64(int64_t v, uint32_t c) {
    if (c == 0u) return v;
    if (v >= 0) return (int64_t)((uint64_t)v >> c);
    return (int64_t)(~((~(uint64_t)v) >> c));
}

static bool gvn_op_is_null_ptr(const GvnCtx *ctx, PirOperand op);

static void gvn_mark_nonnull(GvnCtx *ctx, PirValueId v) {
    if (!ctx->nonnull || v >= ctx->nvals) return;
    PirType vty = ctx->fn->values.data[v].type;
    if (vty.kind != PIR_TYPE_SCALAR || vty.u.scalar != PIR_SCALAR_PTR || vty.addrspace != 0u) {
        return;
    }
    if (!ctx->nonnull[v]) {
        ctx->nonnull[v] = true;
        PIR_VEC_PUSH(&ctx->nonnull_undo, v);
    }
}

static bool gvn_get_srange(const GvnCtx *ctx, PirOperand op, uint32_t bits,
                           int64_t *lo, int64_t *hi) {
    *lo = gvn_smin(bits);
    *hi = gvn_smax(bits);
    uint64_t c = 0u;
    if (get_int_const(ctx, op, bits, &c)) {
        *lo = *hi = pir_sext_bits(c, bits);
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < ctx->nvals &&
        ctx->ranges && ctx->ranges[op.u.val].valid &&
        ctx->ranges[op.u.val].bits == bits) {
        *lo = ctx->ranges[op.u.val].slo;
        *hi = ctx->ranges[op.u.val].shi;
        return true;
    }
    return false;
}

static void gvn_narrow_range(GvnCtx *ctx, PirValueId v, uint32_t bits,
                             int64_t lo, int64_t hi) {
    if (!ctx->ranges || v >= ctx->nvals || bits == 0u || bits > 64u) return;
    int64_t smin = gvn_smin(bits);
    int64_t smax = gvn_smax(bits);
    if (lo < smin) lo = smin;
    if (hi > smax) hi = smax;
    if (lo > hi) return;
    GvnRange cur = ctx->ranges[v];
    if (cur.valid && cur.bits == bits) {
        if (cur.slo > lo) lo = cur.slo;
        if (cur.shi < hi) hi = cur.shi;
        if (lo > hi || (lo == cur.slo && hi == cur.shi)) return;
    } else if (lo == smin && hi == smax) {
        return;
    }
    GvnRangeUndo u = { v, cur };
    PIR_VEC_PUSH(&ctx->range_undo, u);
    ctx->ranges[v].slo   = lo;
    ctx->ranges[v].shi   = hi;
    ctx->ranges[v].bits  = (uint8_t)bits;
    ctx->ranges[v].valid = true;

    /* Back-propagate narrowed ranges through injective conversions and non-overflowing squares. */
    if (v < ctx->fn->values.len) {
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did != PIR_INVALID_ID) {
            const PirInst *d = &ctx->fn->insts.data[did];
            if (d->op == PIR_OP_SEXT && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_VAL) {
                PirValueId src = resolve_alias(ctx, d->operands[0].u.val);
                uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
                if (sbits > 0u && sbits < bits && src < ctx->nvals) {
                    gvn_narrow_range(ctx, src, sbits, lo, hi);
                }
            } else if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
                       d->operands[0].kind == PIR_OPER_VAL) {
                PirValueId src = resolve_alias(ctx, d->operands[0].u.val);
                uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
                if (sbits > 0u && sbits < bits && src < ctx->nvals) {
                    if (lo >= 0 && hi <= gvn_smax(sbits)) {
                        gvn_narrow_range(ctx, src, sbits, lo, hi);
                    } else if (lo == hi && lo >= 0 && (uint64_t)lo <= pir_mask_bits(sbits)) {
                        int64_t sv = pir_sext_bits((uint64_t)lo, sbits);
                        gvn_narrow_range(ctx, src, sbits, sv, sv);
                    }
                }
            } else if (((d->op == PIR_OP_MUL_OVF_S && d->results[0] == v &&
                         d->results[1] != PIR_INVALID_ID && d->results[1] < ctx->nvals &&
                         ctx->ranges[d->results[1]].valid &&
                         ctx->ranges[d->results[1]].slo == 0 &&
                         ctx->ranges[d->results[1]].shi == 0) ||
                        (d->op == PIR_OP_MUL &&
                         (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_UNSAFE_S)) != 0u)) &&
                       d->operand_count == 2u &&
                       d->operands[0].kind == PIR_OPER_VAL &&
                       d->operands[1].kind == PIR_OPER_VAL &&
                       hi >= 0 && hi < smax) {
                PirValueId x0 = resolve_alias(ctx, d->operands[0].u.val);
                PirValueId x1 = resolve_alias(ctx, d->operands[1].u.val);
                if (x0 == x1 && x0 < ctx->nvals) {
                    int64_t r = (int64_t)gvn_isqrt_u64((uint64_t)hi);
                    gvn_narrow_range(ctx, x0, bits, -r, r);
                }
            }
        }
    }
}

static bool is_commutative(const PirInst *ins) {
    PirOpcode op = ins->op;
    if (op == PIR_OP_FADD || op == PIR_OP_FMUL) {
        /* IEEE-754 NaN payload propagation is order-dependent unless [fast] is set. */
        return (ins->flags & PIR_FLAG_FAST) != 0u;
    }
    return op == PIR_OP_ADD || op == PIR_OP_MUL || op == PIR_OP_AND || op == PIR_OP_OR ||
           op == PIR_OP_XOR ||
           op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
           op == PIR_OP_MUL_OVF_S || op == PIR_OP_MUL_OVF_U ||
           op == PIR_OP_MUL_WIDE_S || op == PIR_OP_MUL_WIDE_U ||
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
        case PIR_OPER_IMM_FLOAT: {
            uint64_t ab = pir_imm_float_bits(&a);
            uint64_t bb = pir_imm_float_bits(&b);
            if (ab != bb) return ab < bb;
            return (int)a.type.u.scalar < (int)b.type.u.scalar;
        }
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

static bool is_gvn_ovf_op(PirOpcode op) {
    return op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
           op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
           op == PIR_OP_MUL_OVF_S || op == PIR_OP_MUL_OVF_U;
}

static bool is_gvn_eligible(const PirModule *mod, const PirFunction *fn, const PirInst *ins) {
    if (ins->results[0] == PIR_INVALID_ID) return false;
    if (ins->results[1] != PIR_INVALID_ID) {
        return (is_gvn_ovf_op(ins->op) ||
                ins->op == PIR_OP_MUL_WIDE_U || ins->op == PIR_OP_MUL_WIDE_S) &&
               ins->operand_count == 2u && ins->flags == PIR_FLAG_NONE;
    }
    if (ins->operand_count > 3u) return false;
    if ((ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u &&
        ins->op != PIR_OP_ADD && ins->op != PIR_OP_SUB && ins->op != PIR_OP_MUL) {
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
        if (sk == PIR_SCALAR_F32 || sk == PIR_SCALAR_F64) {
            op.type = pir_type_scalar(sk);
            *out = pir_imm_float_bits(&op);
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

static void gvn_set_alias(GvnCtx *ctx, PirValueId from, PirValueId to) {
    if (from >= ctx->nvals) return;
    to = resolve_alias(ctx, to);
    ctx->alias[from] = to;
    ctx->changed = true;
    if (ctx->use_counts && to < ctx->nvals) {
        uint32_t add = ctx->use_counts[from];
        ctx->use_counts[to] += (add > 0u) ? add : 1u;
    }
}

/* Alias res -> existing and neutralize trapping/UB-flagged ops in place so DCE
 * eliminates the dead instruction rather than keeping it alive as a trap root. */
static void gvn_alias_and_neutralize(GvnCtx *ctx, PirInst *ins, PirValueId res, PirValueId existing) {
    existing = resolve_alias(ctx, existing);
    gvn_set_alias(ctx, res, existing);
    if ((pir_inst_effects(ctx->mod, ctx->fn, ins) & (PIR_EFF_MAY_TRAP | PIR_EFF_HAS_UB_FLAG)) != 0u) {
        PirType rty = ctx->fn->values.data[res].type;
        if (!ins->operands) ins->operands = pir_alloc_ops(ctx->mod, 1u);
        ins->op            = PIR_OP_COPY;
        ins->ty            = rty;
        ins->flags         = PIR_FLAG_NONE;
        ins->align         = 0u;
        ins->imm_u64       = 0u;
        ins->operand_count = 1u;
        ins->operands[0]   = pir_op_val(existing, rty);
    }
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

static bool has_trap_ovf_flag(uint32_t f) {
    return (f & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u;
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
    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits == 0u) return false;
    uint64_t mask = pir_mask_bits(bits);

    /* Unary integer casts on constants (zext/sext/trunc/icvt_s/icvt_u) */
    if (ins->operand_count == 1u &&
        (ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC ||
         ins->op == PIR_OP_ICVT_S || ins->op == PIR_OP_ICVT_U)) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        uint64_t a = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &a)) {
            uint64_t r = 0u;
            if (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ICVT_S) {
                r = (uint64_t)pir_sext_bits(a, sbits) & mask;
            } else {
                r = a & mask;
            }
            rewrite_to_const_int(ctx, ins, r, ins->ty);
            return true;
        }
        return false;
    }

    /* Float-to-int casts on constant/immediate float operands (using op->type) */
    if (ins->operand_count == 1u &&
        (ins->op == PIR_OP_FPTOSI || ins->op == PIR_OP_FPTOUI) &&
        ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (ins->operands[0].type.u.scalar == PIR_SCALAR_F32 ||
         ins->operands[0].type.u.scalar == PIR_SCALAR_F64)) {
        PirScalarType ssk = ins->operands[0].type.u.scalar;
        uint64_t fb = 0u;
        if (get_float_const(ctx, ins->operands[0], ssk, &fb)) {
            double d = 0.0;
            if (ssk == PIR_SCALAR_F32) {
                uint32_t b32 = (uint32_t)(fb & 0xFFFFFFFFu);
                float fv = 0.0f;
                memcpy(&fv, &b32, sizeof(fv));
                d = (double)fv;
            } else {
                memcpy(&d, &fb, sizeof(d));
            }
            bool is_signed = (ins->op == PIR_OP_FPTOSI);
            double lo_lim = is_signed ? -(double)(UINT64_C(1) << (bits - 1u)) : 0.0;
            double hi_lim = is_signed ?  (double)(UINT64_C(1) << (bits - 1u))
                                      : (bits == 64u ? 18446744073709551616.0
                                                     : (double)(UINT64_C(1) << bits));
            double td = trunc(d);
            bool bad = isnan(d) || isinf(d) || td < lo_lim || td >= hi_lim;
            uint64_t r = 0u;
            if (bad) {
                if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) != 0u) {
                    return false; /* Preserve trap/UB */
                }
                /* Default (flagless): saturate */
                if (isnan(d)) {
                    r = 0u;
                } else if (d < lo_lim) {
                    r = is_signed ? ((uint64_t)gvn_smin(bits) & mask) : 0u;
                } else {
                    r = is_signed ? (uint64_t)gvn_smax(bits) : mask;
                }
            } else if (is_signed) {
                r = (uint64_t)(int64_t)td & mask;
            } else {
                r = (uint64_t)td & mask;
            }
            rewrite_to_const_int(ctx, ins, r, ins->ty);
            return true;
        }
        return false;
    }

    /* Bitcast of constant/immediate scalar float or int to equal-width scalar int */
    if (ins->operand_count == 1u && ins->op == PIR_OP_BITCAST &&
        ins->operands[0].type.kind == PIR_TYPE_SCALAR) {
        PirScalarType ssk = ins->operands[0].type.u.scalar;
        if ((ssk == PIR_SCALAR_F32 && bits == 32u) || (ssk == PIR_SCALAR_F64 && bits == 64u)) {
            uint64_t fb = 0u;
            if (get_float_const(ctx, ins->operands[0], ssk, &fb)) {
                rewrite_to_const_int(ctx, ins, fb & mask, ins->ty);
                return true;
            }
        } else {
            uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
            uint64_t a = 0u;
            if (sbits == bits && get_int_const(ctx, ins->operands[0], sbits, &a)) {
                rewrite_to_const_int(ctx, ins, a & mask, ins->ty);
                return true;
            }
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
        int64_t sa = pir_sext_bits(a, bits);
        int64_t sb = pir_sext_bits(b, bits);
        int64_t smin = gvn_smin(bits);
        int64_t smax = gvn_smax(bits);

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
            if (sb == 0) return false; /* Preserve trap/UB on /0 */
            if (sa == smin && sb == -1) {
                if ((ins->flags & PIR_FLAG_WRAP) != 0u) {
                    uint64_t r = (ins->op == PIR_OP_DIV_S) ? ((uint64_t)smin & mask) : 0u;
                    rewrite_to_const_int(ctx, ins, r, ins->ty);
                    return true;
                }
                return false; /* Preserve trap/UB */
            }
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
        uint64_t cres = 0u;
        if (pir_eval_int_cmp_u64(ins->op, a, b, bits, &cres)) {
            rewrite_to_const_int(ctx, ins, cres, pir_type_scalar(PIR_SCALAR_I8));
            return true;
        }
    }
    return false;
}

static bool is_bool_producing_op(PirOpcode op) {
    return (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) ||
           (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE);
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
        if (!pir_cmp_swap(c2->op, &op2)) return false;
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

static PirOperand make_canon_imm(uint64_t v, uint32_t bits, PirType ty) {
    uint64_t mask = pir_mask_bits(bits);
    uint64_t m = v & mask;
    return pir_op_imm_i(m, false, ty);
}

static bool gvn_is_arm64_bitmask_imm(uint64_t val, uint32_t bits) {
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t v = val & full;
    if (v == 0u || v == full) return false;
    if (bits == 32u) v |= (v << 32u);
    for (uint32_t sz = 2u; sz <= bits; sz <<= 1u) {
        uint64_t emask = (sz == 64u) ? UINT64_MAX : ((UINT64_C(1) << sz) - 1u);
        uint64_t elem  = v & emask;
        uint64_t rep   = elem;
        for (uint32_t s = sz; s < 64u; s += sz) rep |= (elem << s);
        if (rep != v) continue;
        if (elem == 0u || elem == emask) return false;
        uint64_t lo  = elem & (0u - elem);
        uint64_t sum = elem + lo;
        if ((sum & (sum - 1u)) == 0u) return true;
        uint64_t inv  = (~elem) & emask;
        uint64_t ilo  = inv & (0u - inv);
        uint64_t isum = inv + ilo;
        return (isum & (isum - 1u)) == 0u;
    }
    return false;
}

static bool fits_target_imm_for_op(const PirTargetSpec *target, PirOpcode op,
                                   uint64_t val, uint32_t bits) {
    uint64_t m = val & pir_mask_bits(bits);
    if (target && target->arch == PIR_ARCH_ARM64 &&
        (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR) &&
        (bits == 32u || bits == 64u) &&
        gvn_is_arm64_bitmask_imm(m, bits)) {
        return true;
    }
    return pir_target_imm_fits_op(target, op, bits, pir_sext_bits(m, bits), m);
}

/* Fold constant %val operands directly into immediate operand slots when they fit
 * native target immediates (leaving large constants as PIR_OP_CONST so LICM hoists them!). */
static void propagate_int_imms(GvnCtx *ctx, PirInst *ins) {
    if (ins->op == PIR_OP_INTTOPTR && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_VAL) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        uint64_t cv = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &cv) && (cv & pir_mask_bits(sbits)) == 0u) {
            PirOperand z = make_canon_imm(0u, sbits, ins->operands[0].type);
            z.has_explicit_type = true;
            ins->operands[0] = z;
        }
        return;
    }

    if (ins->operand_count != 2u) return;

    if (ins->op == PIR_OP_STORE) {
        uint32_t sbits = pir_scalar_int_bits(ins->ty);
        uint64_t sv = 0u;
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[0], sbits, &sv)) {
            int64_t sval = pir_sext_bits(sv, sbits);
            if (pir_target_store_imm_fits(ctx->target, sbits, sval)) {
                ins->operands[0] = make_canon_imm(sv, sbits, ins->ty);
            }
        }
        return;
    }

    if (ins->op == PIR_OP_PTR_ADD) {
        uint32_t pbits = pir_scalar_int_bits(ins->ty);
        if (pbits == 0u) pbits = (uint32_t)ctx->target->ptr_bytes * 8u;
        uint64_t off = 0u;
        if (ins->operands[1].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[1], pbits, &off)) {
            int64_t soff = pir_sext_bits(off, pbits);
            if (pir_target_ptr_add_imm_fits(ctx->target, soff)) {
                if (soff < 0) {
                    ins->operands[1] = pir_op_imm_i((uint64_t)(-soff), true, ins->operands[1].type);
                } else {
                    ins->operands[1] = pir_op_imm_i(off, false, ins->operands[1].type);
                }
            }
        }
        return;
    }

    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits == 0u) return;

    bool is_cmp = (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U);
    bool is_arith_imm = (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                         ins->op == PIR_OP_MUL || ins->op == PIR_OP_MUL_OVF_S ||
                         ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U ||
                         ins->op == PIR_OP_SUB_OVF_S || ins->op == PIR_OP_SUB_OVF_U ||
                         ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
                         ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR ||
                         ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR);
    if (!is_cmp && !is_arith_imm) return;

    uint64_t ca = 0u, cb = 0u;
    bool has_a = (ins->operands[0].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[0], bits, &ca);
    bool has_b = (ins->operands[1].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[1], bits, &cb);
    uint64_t imask = pir_mask_bits(bits);

    /* Fold 0 into sub(0, x) so ISel emits unary `neg` / `rsb #0` / `sub zero, x`. */
    if (pir_target_has_free_sub_zero_imm(ctx->target) &&
        ins->op == PIR_OP_SUB && !has_trap_ovf_flag(ins->flags) &&
        has_a && (ca & imask) == 0u && ins->operands[1].kind == PIR_OPER_VAL) {
        ins->operands[0] = make_canon_imm(0u, bits, ins->ty);
        return;
    }

    /* Rewrite wrap/unflagged/unsafe_s add(x, -k) -> sub(x, k) and sub(x, -k) -> add(x, k)
     * when 1 <= k <= max_k so small negative offsets use positive immediate instructions
     * on unsigned-immediate architectures (ARM64, Thumb-2, ARM32, Thumb-1). */
    uint64_t max_k = (uint64_t)pir_target_unsigned_add_sub_imm_max(ctx->target);
    if (max_k > 0u &&
        (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_U)) == 0u &&
        (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB)) {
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
            ins->op == PIR_OP_MUL_OVF_S ||
            ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR) {
            ins->operands[0] = ins->operands[1];
            ins->operands[1] = make_canon_imm(ca, bits, ins->ty);
        } else if (is_cmp) {
            PirOpcode flipped;
            if (pir_cmp_swap(ins->op, &flipped)) {
                ins->op = flipped;
                ins->operands[0] = ins->operands[1];
                ins->operands[1] = make_canon_imm(ca, bits, ins->ty);
            }
        }
    }
}

static uint64_t gvn_range_known_zero_bits(const GvnCtx *ctx, PirOperand op, uint32_t bits) {
    if (bits == 0u || bits > 64u) return 0u;
    int64_t rlo = 0, rhi = 0;
    if (!gvn_get_srange(ctx, op, bits, &rlo, &rhi) || rlo < 0) return 0u;
    uint64_t tmask = pir_mask_bits(bits);
    uint64_t uhi = (uint64_t)rhi & tmask;
    if (uhi == 0u) return tmask;
    uint32_t top = 0u;
    uint64_t tmp = uhi;
    while (tmp > 1u) { tmp >>= 1u; top++; }
    return (top + 1u < bits) ? ((~((UINT64_C(2) << top) - 1u)) & tmask) : 0u;
}

static uint64_t gvn_known_zero_bits_rec(const GvnCtx *ctx, PirOperand op, uint32_t bits, int depth,
                                        PirValueId assume_v, uint64_t assume_kz, int *budget) {
    if (bits == 0u || bits > 64u || depth > 20 || *budget <= 0) return 0u;
    (*budget)--;
    /* Do not apply current-block path-sensitive ranges when stepping across a block-parameter
     * edge (e.g., loop backedges evaluate operands from the previous iteration). */
    bool allow_ranges = (assume_v == PIR_INVALID_ID);
    uint64_t tmask = pir_mask_bits(bits);
    uint64_t cv = 0u;
    if (get_int_const_ex(ctx, op, bits, allow_ranges, &cv)) {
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
    uint64_t range_kz = allow_ranges ? gvn_range_known_zero_bits(ctx, op, bits) : 0u;
    if (range_kz == tmask) return tmask;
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
                const PirBranchTarget *bt = pir_edge_get_unique_target(ctx->fn, pb, db);
                if (bt && pidx < bt->arg_count) {
                    incs[found++] = bt->args[pidx];
                } else {
                    bad = true;
                }
            }
            if (!bad && found == 2u) {
                for (uint32_t init_i = 0u; init_i < 2u; ++init_i) {
                    uint32_t back_i = 1u - init_i;
                    uint64_t m0 = gvn_known_zero_bits_rec(ctx, incs[init_i], bits, depth + 1, v, 0u, budget);
                    if (m0 == 0u) continue;
                    uint64_t m1 = gvn_known_zero_bits_rec(ctx, incs[back_i], bits, depth + 1, v, m0, budget);
                    uint64_t m = m0 & m1;
                    if (m == m0) return (m | range_kz) & tmask;
                    if (m != 0u) {
                        uint64_t m2 = gvn_known_zero_bits_rec(ctx, incs[back_i], bits, depth + 1, v, m, budget);
                        if ((m2 & m) == m) return (m | range_kz) & tmask;
                    }
                }
            }
        }
        return range_kz;
    }
    if (did >= ctx->fn->insts.len) return range_kz;
    const PirInst *d = &ctx->fn->insts.data[did];

    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return (gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget) | range_kz) & tmask;
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sb = pir_scalar_int_bits(d->operands[0].type);
        if (sb > 0u && sb < bits) {
            uint64_t hi = (~pir_mask_bits(sb)) & tmask;
            uint64_t lo = gvn_known_zero_bits_rec(ctx, d->operands[0], sb, depth + 1, assume_v, assume_kz, budget) & pir_mask_bits(sb);
            return (hi | lo) & tmask;
        }
        return 0u;
    }
    if (d->op == PIR_OP_TRUNC && d->operand_count == 1u) {
        uint32_t sb = pir_scalar_int_bits(d->operands[0].type);
        if (sb > bits && sb <= 64u) {
            return gvn_known_zero_bits_rec(ctx, d->operands[0], sb, depth + 1, assume_v, assume_kz, budget) & tmask;
        }
        return 0u;
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t z0 = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget);
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz, budget);
        return (z0 | z1) & tmask;
    }
    if ((d->op == PIR_OP_OR || d->op == PIR_OP_XOR) && d->operand_count == 2u) {
        uint64_t z0 = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget);
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz, budget);
        return (z0 & z1) & tmask;
    }
    if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const_ex(ctx, d->operands[1], bits, allow_ranges, &sh)) {
            if (sh == 0u) {
                return gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget) & tmask;
            }
            if (sh < (uint64_t)bits) {
                uint64_t az = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget);
                uint64_t top = (~pir_mask_bits(bits - (uint32_t)sh)) & tmask;
                return ((az >> sh) | top) & tmask;
            }
        }
        return 0u;
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const_ex(ctx, d->operands[1], bits, allow_ranges, &sh)) {
            if (sh == 0u) {
                return gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget) & tmask;
            }
            if (sh < (uint64_t)bits) {
                uint64_t az = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz, budget);
                uint64_t bot = pir_mask_bits((uint32_t)sh);
                return ((az << sh) | bot) & tmask;
            }
        }
        return 0u;
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz, budget);
        uint64_t z2 = gvn_known_zero_bits_rec(ctx, d->operands[2], bits, depth + 1, assume_v, assume_kz, budget);
        return (z1 & z2) & tmask;
    }
    if (d->ty.kind == PIR_TYPE_SCALAR && is_bool_producing_op(d->op)) {
        return (~UINT64_C(1)) & tmask;
    }
    return range_kz;
}

static uint64_t gvn_known_zero_bits_op(const GvnCtx *ctx, PirOperand op, uint32_t bits, int depth) {
    int budget = 64;
    return gvn_known_zero_bits_rec(ctx, op, bits, depth, PIR_INVALID_ID, 0u, &budget) |
           gvn_range_known_zero_bits(ctx, op, bits);
}

static bool gvn_is_known_nonneg(const GvnCtx *ctx, const PirInst *d, uint32_t bits) {
    uint64_t sign_bit = UINT64_C(1) << (bits - 1u);
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t xb = pir_scalar_int_bits(d->operands[0].type);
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
static void gvn_invalidate_val_entry(GvnCtx *ctx, const PirInst *old_di,
                                     const PirOperand *old_ops, PirValueId v);
static PirInstId gvn_insert_inst_before(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInst new_ins);
static PirValueId gvn_emit_const_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                        PirType ty, uint64_t val,
                                        uint32_t sline, uint32_t sloc, const char *pfx);
static PirValueId gvn_emit_un_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                     PirOpcode op, PirType res_ty, PirOperand src,
                                     uint32_t sline, uint32_t sloc, const char *pfx);
static PirValueId gvn_emit_bin_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                      PirOpcode op, PirType inst_ty, PirType res_ty,
                                      uint32_t flags, PirOperand lhs, PirOperand rhs,
                                      uint32_t sline, uint32_t sloc, const char *pfx);
static bool gvn_same_int_op(GvnCtx *ctx, PirOperand x, PirOperand y, uint32_t bits);

static bool gvn_extract_range_bound_ex(GvnCtx *ctx, const PirInst *c, bool invert,
                                       PirOperand *x_out, PirType *ty_out, uint32_t *bits_out,
                                       uint64_t *bound_out, bool *is_lo_out, bool *is_signed_out) {
    if (c->operand_count != 2u || c->ty.kind != PIR_TYPE_SCALAR) return false;
    uint32_t xb = pir_scalar_int_bits(c->ty);
    if (xb != 8u && xb != 16u && xb != 32u && xb != 64u) return false;

    PirOpcode op = c->op;
    PirOperand xop;
    uint64_t kv = 0u;
    if (c->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, c->operands[1], xb, &kv)) {
        xop = c->operands[0];
    } else if (c->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, c->operands[0], xb, &kv) &&
               pir_cmp_swap(c->op, &op)) {
        xop = c->operands[1];
    } else {
        return false;
    }
    if (invert && !pir_cmp_invert(op, &op)) {
        return false;
    }
    xop.u.val = resolve_alias(ctx, xop.u.val);
    if (xop.u.val >= ctx->fn->values.len || !pir_type_eq(ctx->fn->values.data[xop.u.val].type, c->ty)) {
        return false;
    }
    xop.type = c->ty;

    uint64_t bound = 0u;
    bool is_lo = false, is_signed = false;
    if (!pir_cmp_const_range_bound(op, kv, xb, &bound, &is_lo, &is_signed)) {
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
static bool gvn_rewrite_inverted_cmp(PirInst *ins, const PirInst *src_cmp) {
    PirOpcode inv;
    if (!pir_cmp_invert(src_cmp->op, &inv)) return false;
    ins->op          = inv;
    ins->ty          = src_cmp->ty;
    ins->flags       = src_cmp->flags;
    ins->operands[0] = src_cmp->operands[0];
    ins->operands[1] = src_cmp->operands[1];
    return true;
}

static void gvn_rewrite_bool_not(GvnCtx *ctx, PirInst *ins, PirValueId bv) {
    PirInstId did = (bv < ctx->fn->values.len) ? ctx->fn->values.data[bv].def_inst : PIR_INVALID_ID;
    if (did != PIR_INVALID_ID && did < ctx->fn->insts.len &&
        gvn_rewrite_inverted_cmp(ins, &ctx->fn->insts.data[did])) {
        return;
    }
    PirType i8_ty    = pir_type_scalar(PIR_SCALAR_I8);
    ins->op          = PIR_OP_CMP_EQ;
    ins->ty          = i8_ty;
    ins->flags       = PIR_FLAG_NONE;
    ins->operands[0] = pir_op_val(bv, i8_ty);
    ins->operands[1] = make_canon_imm(0u, 8u, i8_ty);
}

static bool gvn_prefer_sext_i32_to_i64(const PirTargetSpec *target) {
    return target && target->caps.prefer_sext_i32;
}

static bool gvn_prefer_signed_i32_cmp(const PirTargetSpec *target) {
    return target && target->caps.prefer_signed_i32_cmp;
}

/* Strip low-bits-preserving ops (copy, zext/sext/trunc >= dst_bits, and with
 * mask covering low dst_bits, and non-trapping add/sub with constant) to detect
 * mod-2^dst_bits ring cancellation such as trunc.i8(sub(zext(trunc.i8(add(x, 1))), 1)). */
static bool gvn_unwrap_low_bits_addsub(GvnCtx *ctx, PirOperand op, uint32_t dst_bits,
                                       PirOperand *base_out, uint64_t *delta_out,
                                       bool *saw_addsub_out) {
    uint64_t dmask = pir_mask_bits(dst_bits);
    uint64_t delta = 0u;
    bool saw_addsub = false;
    PirOperand cur = op;

    for (int step = 0; step < 6; ++step) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= ctx->nvals) break;
        PirValueId v = resolve_alias(ctx, cur.u.val);
        cur.u.val = v;
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) break;
        const PirInst *d = &ctx->fn->insts.data[did];
        uint32_t dbits = pir_scalar_int_bits(d->ty);
        if (dbits < dst_bits || dbits > 64u) break;

        if (d->op == PIR_OP_COPY && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL) {
            cur = d->operands[0];
            continue;
        }
        if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_TRUNC) &&
            d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
            uint32_t ibits = pir_scalar_int_bits(d->operands[0].type);
            if (ibits >= dst_bits && ibits <= 64u) {
                cur = d->operands[0];
                continue;
            }
            break;
        }
        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
            uint64_t mc = 0u;
            if (get_int_const(ctx, d->operands[1], dbits, &mc) &&
                (mc & dmask) == dmask && d->operands[0].kind == PIR_OPER_VAL) {
                cur = d->operands[0];
                continue;
            }
            if (get_int_const(ctx, d->operands[0], dbits, &mc) &&
                (mc & dmask) == dmask && d->operands[1].kind == PIR_OPER_VAL) {
                cur = d->operands[1];
                continue;
            }
            break;
        }
        if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u &&
            !has_trap_ovf_flag(d->flags)) {
            uint64_t c = 0u;
            if (d->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, d->operands[1], dbits, &c)) {
                uint64_t term = (d->op == PIR_OP_SUB) ? (UINT64_C(0) - c) : c;
                delta = (delta + term) & dmask;
                saw_addsub = true;
                cur = d->operands[0];
                continue;
            }
            if (d->op == PIR_OP_ADD && d->operands[1].kind == PIR_OPER_VAL &&
                get_int_const(ctx, d->operands[0], dbits, &c)) {
                delta = (delta + c) & dmask;
                saw_addsub = true;
                cur = d->operands[1];
                continue;
            }
            break;
        }
        break;
    }

    if (!saw_addsub || cur.kind != PIR_OPER_VAL || cur.u.val >= ctx->nvals) return false;
    cur.u.val = resolve_alias(ctx, cur.u.val);
    *base_out       = cur;
    *delta_out      = delta;
    *saw_addsub_out = saw_addsub;
    return true;
}

/* Redundant trunc(zext(x)) / trunc(sext(x)) -> x, zext(trunc(x)) -> x, and sext <-> zext. */
static bool gvn_fold_cast(GvnCtx *ctx, PirInst *ins, PirValueId res) {
    if (ins->operand_count != 1u || ins->operands[0].kind != PIR_OPER_VAL ||
        ins->ty.kind != PIR_TYPE_SCALAR) {
        return false;
    }
    uint32_t dst_bits = pir_scalar_int_bits(ins->ty);
    uint32_t src_bits = pir_scalar_int_bits(ins->operands[0].type);
    PirValueId sv = ins->operands[0].u.val;
    if (dst_bits == 0u || sv >= ctx->nvals) return false;

    PirInstId did = ctx->fn->values.data[sv].def_inst;

    /* On 64-bit canonical-sign-ext RISC (RV64/LoongArch64/MIPS64), sext.i64(i32) is a
     * 0-insn no-op whereas zext.i64(i32) requires explicit masking/shifts. Canonicalize
     * zext.i64(nonneg i32) -> sext.i64 (including block params with proven range >= 0). */
    if (ins->op == PIR_OP_ZEXT && src_bits == 32u && dst_bits == 64u &&
        gvn_prefer_sext_i32_to_i64(ctx->target)) {
        int64_t lo = 0, hi = 0;
        bool nonneg = (gvn_get_srange(ctx, ins->operands[0], 32u, &lo, &hi) && lo >= 0) ||
                      (((gvn_known_zero_bits_op(ctx, ins->operands[0], 32u, 0) >> 31u) & 1u) != 0u) ||
                      (did != PIR_INVALID_ID && gvn_is_known_nonneg(ctx, &ctx->fn->insts.data[did], 32u));
        if (nonneg) {
            ins->op = PIR_OP_SEXT;
            return false;
        }
    }

    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &ctx->fn->insts.data[did];

    if (ins->op == PIR_OP_TRUNC &&
        (d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) &&
        d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
        if (pir_type_eq(d->operands[0].type, ins->ty)) {
            gvn_set_alias(ctx, res, d->operands[0].u.val);
            return true;
        }
        uint32_t inner_bits = pir_scalar_int_bits(d->operands[0].type);
        if (inner_bits > dst_bits && inner_bits < src_bits) {
            ins->operands[0] = d->operands[0];
            ins->operands[0].u.val = resolve_alias(ctx, ins->operands[0].u.val);
            return false;
        }
    }
    /* trunc.iN(and.iM(x, C)) -> trunc.iN(x) when C preserves all low N bits. */
    if (ins->op == PIR_OP_TRUNC && d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint32_t sbits = pir_scalar_int_bits(d->ty);
        uint64_t dmask = pir_mask_bits(dst_bits);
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
    /* Mod-2^N ring cancellation: trunc.iN(sub(zext/sext/and(add(x, c)), c)) -> trunc.iN(x) or x. */
    if (ins->op == PIR_OP_TRUNC && dst_bits > 0u && dst_bits < 64u) {
        PirOperand base_op;
        uint64_t delta = 0u;
        bool saw_addsub = false;
        if (gvn_unwrap_low_bits_addsub(ctx, ins->operands[0], dst_bits,
                                       &base_op, &delta, &saw_addsub) &&
            saw_addsub && delta == 0u) {
            uint32_t bbits = pir_scalar_int_bits(base_op.type);
            if (pir_type_eq(base_op.type, ins->ty)) {
                gvn_set_alias(ctx, res, base_op.u.val);
                return true;
            }
            if (bbits > dst_bits && bbits <= 64u) {
                ins->operands[0] = base_op;
                return false;
            }
        }
    }
    if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) && d->op == PIR_OP_TRUNC &&
        d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
        uint32_t mid_bits = pir_scalar_int_bits(d->ty);
        uint32_t x_bits   = pir_scalar_int_bits(d->operands[0].type);
        PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
        if (mid_bits > 0u && mid_bits < dst_bits && xv < ctx->nvals) {
            if (pir_type_eq(d->operands[0].type, ins->ty)) {
                bool no_loss = false;
                if (ins->op == PIR_OP_ZEXT) {
                    uint64_t mid_mask = pir_mask_bits(mid_bits);
                    uint64_t dst_mask = pir_mask_bits(dst_bits);
                    uint64_t kz = gvn_known_zero_bits_op(ctx, d->operands[0], dst_bits, 0);
                    if (((~mid_mask) & dst_mask & (~kz)) == 0u) {
                        no_loss = true;
                    }
                } else {
                    int64_t xlo = 0, xhi = 0;
                    if (gvn_get_srange(ctx, d->operands[0], dst_bits, &xlo, &xhi) &&
                        xlo >= gvn_smin(mid_bits) && xhi <= gvn_smax(mid_bits)) {
                        no_loss = true;
                    }
                }
                if (no_loss) {
                    gvn_set_alias(ctx, res, xv);
                    return true;
                }
                /* Canonicalize/CSE zext.iN(trunc.iK(x: iN)) with and.iN(x, (1<<K)-1). */
                if (ins->op == PIR_OP_ZEXT && (mid_bits == 8u || mid_bits == 16u || mid_bits == 32u)) {
                    uint64_t mid_mask = pir_mask_bits(mid_bits);
                    PirOperand aops[2] = {
                        pir_op_val(xv, ins->ty),
                        pir_op_imm_i(mid_mask, false, ins->ty)
                    };
                    PirInst aprobe = pir_make_inst(PIR_OP_AND, ins->ty, 0u, 0u);
                    aprobe.operand_count = 2u;
                    PirValueId existing = gvn_lookup_expr(ctx, &aprobe, aops);
                    if (existing != PIR_INVALID_ID) {
                        gvn_set_alias(ctx, res, existing);
                        return true;
                    }
                    if (mid_bits == 8u) {
                        ins->op            = PIR_OP_AND;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                        ins->operands[0]   = aops[0];
                        ins->operands[1]   = aops[1];
                        ins->operand_count = 2u;
                        return false;
                    }
                }
            } else if (ins->op == PIR_OP_ZEXT && x_bits > dst_bits &&
                       (mid_bits == 8u || mid_bits == 16u || mid_bits == 32u)) {
                /* Cross-width CSE: zext.iN(trunc.iK(x: iM)) when and.iM(x, (1<<K)-1) exists -> trunc.iN(existing). */
                uint64_t mid_mask = pir_mask_bits(mid_bits);
                PirType xty = d->operands[0].type;
                PirOperand aops[2] = {
                    pir_op_val(xv, xty),
                    pir_op_imm_i(mid_mask, false, xty)
                };
                PirInst aprobe = pir_make_inst(PIR_OP_AND, xty, 0u, 0u);
                aprobe.operand_count = 2u;
                PirValueId existing = gvn_lookup_expr(ctx, &aprobe, aops);
                if (existing != PIR_INVALID_ID) {
                    ins->op            = PIR_OP_TRUNC;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands[0]   = pir_op_val(existing, xty);
                    ins->operand_count = 1u;
                    return false;
                }
            }
        }
    }
    /* Reuse-gated stencil/LUT index folding:
     *   sext.i64(add/sub.i32 x, k) -> add/sub.i64(sext/zext x, k)
     *   zext.i64(add/sub.i32 x, k) -> add/sub.i64(zext/sext x, k)
     * when range/flag/known-zero analysis proves x + k cannot wrap i32 (signed for sext,
     * unsigned for zext) and sext/zext(x) already exists in GVN. */
    if (ctx->aggressive && (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
        dst_bits == 64u && src_bits == 32u &&
        (d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u &&
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        PirOperand x_op;
        int64_t delta = 0;
        bool has_k = false;
        uint64_t kc = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], 32u, &kc)) {
            x_op = d->operands[0];
            delta = pir_sext_bits(kc, 32u);
            if (d->op == PIR_OP_SUB) delta = -delta;
            has_k = true;
        } else if (d->op == PIR_OP_ADD && d->operands[1].kind == PIR_OPER_VAL &&
                   get_int_const(ctx, d->operands[0], 32u, &kc)) {
            x_op = d->operands[1];
            delta = pir_sext_bits(kc, 32u);
            has_k = true;
        }
        if (has_k && delta != 0 && delta > -2147483648LL && delta < 2147483648LL) {
            int64_t xlo = 0, xhi = 0;
            bool got_sr = gvn_get_srange(ctx, x_op, 32u, &xlo, &xhi);
            uint64_t x_kz = gvn_known_zero_bits_op(ctx, x_op, 32u, 0);
            uint64_t x_max_u = (~x_kz) & UINT64_C(0xFFFFFFFF);
            bool x_nonneg = (got_sr && xlo >= 0) || (((x_kz >> 31u) & 1u) != 0u);
            bool no_wrap = false;
            if (ins->op == PIR_OP_SEXT) {
                bool d_nsw = ((d->flags & PIR_FLAG_UNSAFE_S) != 0u);
                bool has_srange = got_sr && xlo + delta >= -2147483648LL && xhi + delta <= 2147483647LL;
                no_wrap = d_nsw || has_srange;
            } else {
                bool d_nuw = ((d->flags & PIR_FLAG_UNSAFE_U) != 0u) &&
                             ((delta > 0 && d->op == PIR_OP_ADD) ||
                              (delta < 0 && d->op == PIR_OP_SUB));
                bool has_urange = got_sr && xlo >= 0 && xlo + delta >= 0 &&
                                  xhi + delta <= INT64_C(0xFFFFFFFF);
                bool has_kz_ok = (delta > 0) &&
                                 (x_max_u + (uint64_t)delta <= UINT64_C(0xFFFFFFFF));
                no_wrap = d_nuw || has_urange || has_kz_ok;
            }
            if (no_wrap) {
                x_op.u.val = resolve_alias(ctx, x_op.u.val);
                PirOperand pop[1] = { x_op };
                PirInst probe = pir_make_inst(ins->op, ins->ty, 0u, 0u);
                probe.operand_count = 1u;
                PirValueId ext_v = gvn_lookup_expr(ctx, &probe, pop);
                if (ext_v == PIR_INVALID_ID && x_nonneg) {
                    probe.op = (ins->op == PIR_OP_SEXT) ? PIR_OP_ZEXT : PIR_OP_SEXT;
                    ext_v = gvn_lookup_expr(ctx, &probe, pop);
                }
                if (ext_v != PIR_INVALID_ID) {
                    PirType i64_ty = ins->ty;
                    ins->op            = (delta < 0) ? PIR_OP_SUB : PIR_OP_ADD;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                    ins->operands[0]   = pir_op_val(ext_v, i64_ty);
                    ins->operands[1]   = pir_op_imm_i((uint64_t)(delta < 0 ? -delta : delta), false, i64_ty);
                    ins->operand_count = 2u;
                    return false;
                }
            }
        }
    }
    /* sext(x) -> zext(x) when x is provably non-negative (MSB known 0), except when the
     * target keeps 32-bit GPR values canonically sign-extended to 64 bits. */
    if (ins->op == PIR_OP_SEXT && src_bits > 0u && src_bits < dst_bits &&
        !(src_bits == 32u && dst_bits == 64u && gvn_prefer_sext_i32_to_i64(ctx->target)) &&
        (gvn_is_known_nonneg(ctx, d, src_bits) ||
         ((gvn_known_zero_bits_op(ctx, ins->operands[0], src_bits, 0) >> (src_bits - 1u)) & 1u) != 0u)) {
        ins->op = PIR_OP_ZEXT;
        return false;
    }
    return false;
}

/* Signed/unsigned-zero, known-bounds, cmp(select), and boolean cmp_eq/cmp_ne folds. */
static void gvn_push_sym_rel(GvnCtx *ctx, PirValueId lhs, PirValueId rhs,
                             uint32_t bits, GvnRelKind kind) {
    if (!ctx->aggressive || bits == 0u || bits > 64u || ctx->sym_rels.len >= 256u) return;
    if (lhs >= ctx->nvals || rhs >= ctx->nvals) return;
    lhs = resolve_alias(ctx, lhs);
    rhs = resolve_alias(ctx, rhs);
    if (lhs == rhs || lhs >= ctx->nvals || rhs >= ctx->nvals) return;
    if ((kind == GVN_REL_EQ || kind == GVN_REL_NE) && lhs > rhs) {
        PirValueId tmp = lhs;
        lhs = rhs;
        rhs = tmp;
    }
    for (uint32_t i = 0u; i < ctx->sym_rels.len; ++i) {
        const GvnSymRel *r = &ctx->sym_rels.data[i];
        if (r->bits == (uint8_t)bits && r->kind == (uint8_t)kind &&
            r->lhs == lhs && r->rhs == rhs) {
            return;
        }
    }
    GvnSymRel nr = { lhs, rhs, (uint8_t)bits, (uint8_t)kind };
    PIR_VEC_PUSH(&ctx->sym_rels, nr);

    /* Unwrap matching sign/zero extensions or range-preserving truncations. */
    if (lhs < ctx->fn->values.len && rhs < ctx->fn->values.len) {
        PirInstId ldid = ctx->fn->values.data[lhs].def_inst;
        PirInstId rdid = ctx->fn->values.data[rhs].def_inst;
        if (ldid != PIR_INVALID_ID && rdid != PIR_INVALID_ID) {
            const PirInst *ld = &ctx->fn->insts.data[ldid];
            const PirInst *rd = &ctx->fn->insts.data[rdid];
            if (ld->op == rd->op && ld->operand_count == 1u && rd->operand_count == 1u &&
                ld->operands[0].kind == PIR_OPER_VAL && rd->operands[0].kind == PIR_OPER_VAL) {
                uint32_t lsb = pir_scalar_int_bits(ld->operands[0].type);
                uint32_t rsb = pir_scalar_int_bits(rd->operands[0].type);
                if (lsb > 0u && lsb == rsb && lsb <= 64u) {
                    if (ld->op == PIR_OP_SEXT &&
                        (kind == GVN_REL_LE_S || kind == GVN_REL_LT_S ||
                         kind == GVN_REL_EQ || kind == GVN_REL_NE)) {
                        gvn_push_sym_rel(ctx, ld->operands[0].u.val, rd->operands[0].u.val, lsb, kind);
                    } else if (ld->op == PIR_OP_ZEXT &&
                               (kind == GVN_REL_LE_U || kind == GVN_REL_LT_U ||
                                kind == GVN_REL_EQ || kind == GVN_REL_NE)) {
                        gvn_push_sym_rel(ctx, ld->operands[0].u.val, rd->operands[0].u.val, lsb, kind);
                    } else if (ld->op == PIR_OP_TRUNC &&
                               (kind == GVN_REL_EQ || kind == GVN_REL_NE ||
                                kind == GVN_REL_LE_S || kind == GVN_REL_LT_S)) {
                        int64_t llo = 0, lhi = 0, rlo = 0, rhi = 0;
                        int64_t dsmin = gvn_smin(bits), dsmax = gvn_smax(bits);
                        if (gvn_get_srange(ctx, ld->operands[0], lsb, &llo, &lhi) &&
                            gvn_get_srange(ctx, rd->operands[0], rsb, &rlo, &rhi) &&
                            llo >= dsmin && lhi <= dsmax && rlo >= dsmin && rhi <= dsmax) {
                            gvn_push_sym_rel(ctx, ld->operands[0].u.val, rd->operands[0].u.val, lsb, kind);
                        }
                    }
                }
            }
        }
    }
}

/* Query direct symbolic relations (bitmask: bit k set iff GvnRelKind k holds for (a, b)). */
static uint32_t gvn_sym_direct_mask(const GvnCtx *ctx, PirValueId a, PirValueId b, uint32_t bits) {
    uint32_t mask = 0u;
    if (a == b) {
        return (1u << GVN_REL_EQ) | (1u << GVN_REL_LE_S) | (1u << GVN_REL_LE_U);
    }
    for (uint32_t i = 0u; i < ctx->sym_rels.len; ++i) {
        const GvnSymRel *r = &ctx->sym_rels.data[i];
        if (r->bits != (uint8_t)bits) continue;
        if (r->lhs == a && r->rhs == b) {
            mask |= (1u << r->kind);
        } else if (r->lhs == b && r->rhs == a &&
                   (r->kind == GVN_REL_EQ || r->kind == GVN_REL_NE)) {
            mask |= (1u << r->kind);
        }
    }
    return mask;
}

static int gvn_eval_cmp_from_sym_masks(PirOpcode op, uint32_t ab, uint32_t ba) {
    bool eq   = ((ab | ba) & (1u << GVN_REL_EQ)) != 0u;
    bool ne   = ((ab | ba) & (1u << GVN_REL_NE)) != 0u;
    bool lt_s = (ab & (1u << GVN_REL_LT_S)) != 0u;
    bool le_s = lt_s || eq || ((ab & (1u << GVN_REL_LE_S)) != 0u);
    bool gt_s = (ba & (1u << GVN_REL_LT_S)) != 0u;
    bool ge_s = gt_s || eq || ((ba & (1u << GVN_REL_LE_S)) != 0u);
    bool lt_u = (ab & (1u << GVN_REL_LT_U)) != 0u;
    bool le_u = lt_u || eq || ((ab & (1u << GVN_REL_LE_U)) != 0u);
    bool gt_u = (ba & (1u << GVN_REL_LT_U)) != 0u;
    bool ge_u = gt_u || eq || ((ba & (1u << GVN_REL_LE_U)) != 0u);
    if (le_s && ge_s) eq = true;
    if (le_u && ge_u) eq = true;
    if (lt_s || gt_s || lt_u || gt_u) ne = true;

    if (op == PIR_OP_CMP_EQ)   { if (eq) return 1; if (ne) return 0; }
    if (op == PIR_OP_CMP_NE)   { if (ne) return 1; if (eq) return 0; }
    if (op == PIR_OP_CMP_LT_S) { if (lt_s) return 1; if (ge_s) return 0; }
    if (op == PIR_OP_CMP_LE_S) { if (le_s) return 1; if (gt_s) return 0; }
    if (op == PIR_OP_CMP_GT_S) { if (gt_s) return 1; if (le_s) return 0; }
    if (op == PIR_OP_CMP_GE_S) { if (ge_s) return 1; if (lt_s) return 0; }
    if (op == PIR_OP_CMP_LT_U) { if (lt_u) return 1; if (ge_u) return 0; }
    if (op == PIR_OP_CMP_LE_U) { if (le_u) return 1; if (gt_u) return 0; }
    if (op == PIR_OP_CMP_GT_U) { if (gt_u) return 1; if (le_u) return 0; }
    if (op == PIR_OP_CMP_GE_U) { if (ge_u) return 1; if (lt_u) return 0; }
    return -1;
}

/* Fold cmp(a, b) using scoped symbolic relational facts (direct + 1-step transitivity). */
static int gvn_query_sym_cmp(const GvnCtx *ctx, PirOpcode op,
                             PirValueId a, PirValueId b, uint32_t bits) {
    if (!ctx->aggressive || ctx->sym_rels.len == 0u || bits == 0u || bits > 64u) return -1;
    a = resolve_alias((GvnCtx *)ctx, a);
    b = resolve_alias((GvnCtx *)ctx, b);
    uint32_t ab = gvn_sym_direct_mask(ctx, a, b, bits);
    uint32_t ba = gvn_sym_direct_mask(ctx, b, a, bits);
    int res = gvn_eval_cmp_from_sym_masks(op, ab, ba);
    if (res >= 0) return res;

    /* 1-step transitivity: a rel mid and mid rel b (or symmetric b -> mid -> a). */
    for (uint32_t i = 0u; i < ctx->sym_rels.len; ++i) {
        const GvnSymRel *r = &ctx->sym_rels.data[i];
        if (r->bits != (uint8_t)bits) continue;
        if (r->kind == GVN_REL_EQ) {
            if (r->lhs == a || r->rhs == a) {
                PirValueId mid = (r->lhs == a) ? r->rhs : r->lhs;
                ab |= gvn_sym_direct_mask(ctx, mid, b, bits);
                ba |= gvn_sym_direct_mask(ctx, b, mid, bits);
            } else if (r->lhs == b || r->rhs == b) {
                PirValueId mid = (r->lhs == b) ? r->rhs : r->lhs;
                ab |= gvn_sym_direct_mask(ctx, a, mid, bits);
                ba |= gvn_sym_direct_mask(ctx, mid, a, bits);
            }
        } else if (r->lhs == a && (r->kind == GVN_REL_LE_S || r->kind == GVN_REL_LT_S)) {
            uint32_t mb = gvn_sym_direct_mask(ctx, r->rhs, b, bits);
            if ((mb & ((1u << GVN_REL_LT_S) | (1u << GVN_REL_LE_S) | (1u << GVN_REL_EQ))) != 0u) {
                if (r->kind == GVN_REL_LT_S || (mb & (1u << GVN_REL_LT_S)) != 0u) {
                    ab |= (1u << GVN_REL_LT_S);
                } else {
                    ab |= (1u << GVN_REL_LE_S);
                }
            }
        } else if (r->lhs == b && (r->kind == GVN_REL_LE_S || r->kind == GVN_REL_LT_S)) {
            uint32_t ma = gvn_sym_direct_mask(ctx, r->rhs, a, bits);
            if ((ma & ((1u << GVN_REL_LT_S) | (1u << GVN_REL_LE_S) | (1u << GVN_REL_EQ))) != 0u) {
                if (r->kind == GVN_REL_LT_S || (ma & (1u << GVN_REL_LT_S)) != 0u) {
                    ba |= (1u << GVN_REL_LT_S);
                } else {
                    ba |= (1u << GVN_REL_LE_S);
                }
            }
        } else if (r->lhs == a && (r->kind == GVN_REL_LE_U || r->kind == GVN_REL_LT_U)) {
            uint32_t mb = gvn_sym_direct_mask(ctx, r->rhs, b, bits);
            if ((mb & ((1u << GVN_REL_LT_U) | (1u << GVN_REL_LE_U) | (1u << GVN_REL_EQ))) != 0u) {
                if (r->kind == GVN_REL_LT_U || (mb & (1u << GVN_REL_LT_U)) != 0u) {
                    ab |= (1u << GVN_REL_LT_U);
                } else {
                    ab |= (1u << GVN_REL_LE_U);
                }
            }
        } else if (r->lhs == b && (r->kind == GVN_REL_LE_U || r->kind == GVN_REL_LT_U)) {
            uint32_t ma = gvn_sym_direct_mask(ctx, r->rhs, a, bits);
            if ((ma & ((1u << GVN_REL_LT_U) | (1u << GVN_REL_LE_U) | (1u << GVN_REL_EQ))) != 0u) {
                if (r->kind == GVN_REL_LT_U || (ma & (1u << GVN_REL_LT_U)) != 0u) {
                    ba |= (1u << GVN_REL_LT_U);
                } else {
                    ba |= (1u << GVN_REL_LE_U);
                }
            }
        }
    }
    return gvn_eval_cmp_from_sym_masks(op, ab, ba);
}

static void gvn_push_sym_diff(GvnCtx *ctx, PirValueId hi, PirValueId lo,
                              uint64_t min_gap, uint32_t bits, bool is_unsigned) {
    if (!ctx->aggressive || min_gap == 0u || bits == 0u || bits > 64u ||
        ctx->sym_diffs.len >= 256u) {
        return;
    }
    if (hi >= ctx->nvals || lo >= ctx->nvals) return;
    hi = resolve_alias(ctx, hi);
    lo = resolve_alias(ctx, lo);
    if (hi == lo || hi >= ctx->nvals || lo >= ctx->nvals) return;
    for (uint32_t i = 0u; i < ctx->sym_diffs.len; ++i) {
        const GvnSymDiff *d = &ctx->sym_diffs.data[i];
        if (d->hi == hi && d->lo == lo && d->bits == (uint8_t)bits &&
            d->is_unsigned == is_unsigned && d->min_gap >= min_gap) {
            return;
        }
    }
    GvnSymDiff nd;
    nd.hi          = hi;
    nd.lo          = lo;
    nd.min_gap     = min_gap;
    nd.bits        = (uint8_t)bits;
    nd.is_unsigned = is_unsigned;
    PIR_VEC_PUSH(&ctx->sym_diffs, nd);
}

/* Query maximum proven mathematical gap (hi - lo >= gap >= 1) from scoped sym_diffs.
 * Returns 0 if no diff fact exists. Sets *any_signed_out / *any_unsigned_out. */
static uint64_t gvn_query_sym_diff(const GvnCtx *ctx, PirValueId hi, PirValueId lo,
                                   uint32_t bits, bool *has_signed_out, bool *has_unsigned_out) {
    if (!ctx->aggressive || ctx->sym_diffs.len == 0u || bits == 0u || bits > 64u) return 0u;
    hi = resolve_alias((GvnCtx *)ctx, hi);
    lo = resolve_alias((GvnCtx *)ctx, lo);
    uint64_t best = 0u;
    bool hs = false, hu = false;
    for (uint32_t i = 0u; i < ctx->sym_diffs.len; ++i) {
        const GvnSymDiff *d = &ctx->sym_diffs.data[i];
        if (d->hi == hi && d->lo == lo && d->bits == (uint8_t)bits) {
            if (d->min_gap > best) best = d->min_gap;
            if (d->is_unsigned) hu = true;
            else hs = true;
        }
    }
    if (has_signed_out)   *has_signed_out   = hs;
    if (has_unsigned_out) *has_unsigned_out = hu;
    return best;
}

/* Check whether sub(hi, lo) (already proven hi - lo >= gap >= 1 in Z) cannot signed-overflow
 * in `bits`-bit two's-complement arithmetic. */
static bool gvn_sym_diff_sub_no_signed_ovf(const GvnCtx *ctx, const PirInst *sub_ins,
                                           PirOperand hi_op, PirOperand lo_op,
                                           uint32_t bits, bool has_signed, bool has_unsigned) {
    if (sub_ins && (sub_ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_TRAP_S)) != 0u) {
        return true;
    }
    int64_t smax = gvn_smax(bits);
    int64_t nlo = 0, nhi = 0, qlo = 0, qhi = 0;
    bool got_n = gvn_get_srange(ctx, hi_op, bits, &nlo, &nhi);
    bool got_q = gvn_get_srange(ctx, lo_op, bits, &qlo, &qhi);
    if (has_signed) {
        if (got_q && qlo >= 0) return true;
        int64_t diff_hi = 0;
        if (got_n && got_q && gvn_safe_sub_i64(nhi, qlo, &diff_hi) && diff_hi <= smax) {
            return true;
        }
    }
    if (has_unsigned && got_n && nlo >= 0) {
        return true;
    }
    return false;
}

/* Fold compares driven by scoped relational-difference facts (e.g. from loop-entry guards
 * like `q < n - 3` or `q + 3 < n`):
 *   - `cmp(sub(n, q), K)` (unsigned/eq/ne unconditionally; signed when non-overflowing)
 *   - `cmp(add(q, C), n)` and `cmp(q, sub(n, C))` when `0 < C <= min_gap`. */
static int gvn_fold_cmp_sym_diff(const GvnCtx *ctx, PirOpcode op,
                                 PirOperand lhs, PirOperand rhs, uint32_t bits) {
    if (!ctx->aggressive || ctx->sym_diffs.len == 0u || bits == 0u || bits > 64u) return -1;
    uint64_t mask = pir_mask_bits(bits);
    int64_t smax  = gvn_smax(bits);

    /* Form 1: cmp(sub(n, q), K) or cmp(K, sub(n, q)). */
    {
        PirOpcode cop = op;
        PirOperand sub_op;
        uint64_t ku = 0u;
        bool have_k = false;
        if (lhs.kind == PIR_OPER_VAL && get_int_const(ctx, rhs, bits, &ku)) {
            sub_op = lhs;
            have_k = true;
        } else if (rhs.kind == PIR_OPER_VAL && get_int_const(ctx, lhs, bits, &ku) &&
                   pir_cmp_swap(cop, &cop)) {
            sub_op = rhs;
            have_k = true;
        }
        if (have_k) {
            PirValueId sv = resolve_alias((GvnCtx *)ctx, sub_op.u.val);
            if (sv < ctx->fn->values.len) {
                PirInstId sdid = ctx->fn->values.data[sv].def_inst;
                if (sdid != PIR_INVALID_ID) {
                    const PirInst *sd = &ctx->fn->insts.data[sdid];
                    if ((sd->op == PIR_OP_SUB || (sd->op == PIR_OP_SUB_OVF_S && sd->results[0] == sv)) &&
                        sd->operand_count == 2u && pir_scalar_int_bits(sd->ty) == bits &&
                        sd->operands[0].kind == PIR_OPER_VAL && sd->operands[1].kind == PIR_OPER_VAL) {
                        bool hs = false, hu = false;
                        uint64_t gap = gvn_query_sym_diff(ctx, sd->operands[0].u.val,
                                                          sd->operands[1].u.val, bits, &hs, &hu);
                        if (gap > 0u) {
                            ku &= mask;
                            /* Unsigned and EQ/NE: modular (n - q) equals exact mathematical
                             * n - q in [gap, 2^bits - 1] unconditionally! */
                            if (cop == PIR_OP_CMP_EQ   && ku <  gap) return 0;
                            if (cop == PIR_OP_CMP_NE   && ku <  gap) return 1;
                            if (cop == PIR_OP_CMP_LT_U && ku <= gap) return 0;
                            if (cop == PIR_OP_CMP_LE_U && ku <  gap) return 0;
                            if (cop == PIR_OP_CMP_GE_U && ku <= gap) return 1;
                            if (cop == PIR_OP_CMP_GT_U && ku <  gap) return 1;
                            /* Signed compares: require non-overflowing sub(n, q). */
                            if (gap <= (uint64_t)smax &&
                                gvn_sym_diff_sub_no_signed_ovf(ctx, sd, sd->operands[0],
                                                               sd->operands[1], bits, hs, hu)) {
                                int64_t ks = pir_sext_bits(ku, bits);
                                int64_t sgap = (int64_t)gap;
                                if (cop == PIR_OP_CMP_LT_S && ks <= sgap) return 0;
                                if (cop == PIR_OP_CMP_LE_S && ks <  sgap) return 0;
                                if (cop == PIR_OP_CMP_GE_S && ks <= sgap) return 1;
                                if (cop == PIR_OP_CMP_GT_S && ks <  sgap) return 1;
                                if (cop == PIR_OP_CMP_EQ   && ks <  sgap) return 0;
                                if (cop == PIR_OP_CMP_NE   && ks <  sgap) return 1;
                            }
                        }
                    }
                }
            }
        }
    }

    /* Form 2: cmp(add(q, C), n) or cmp(q, sub(n, C)) (and swapped operand order)
     * when hi - lo >= gap and 0 < C <= gap (neither add nor sub can wrap!). */
    if (lhs.kind == PIR_OPER_VAL && rhs.kind == PIR_OPER_VAL) {
        for (int sw = 0; sw < 2; ++sw) {
            PirOpcode cop = op;
            if (sw == 1 && !pir_cmp_swap(cop, &cop)) continue;
            PirValueId lv = resolve_alias((GvnCtx *)ctx, (sw == 0) ? lhs.u.val : rhs.u.val);
            PirValueId rv = resolve_alias((GvnCtx *)ctx, (sw == 0) ? rhs.u.val : lhs.u.val);
            if (lv >= ctx->fn->values.len || rv >= ctx->fn->values.len) continue;

            /* Subform 2a: lv = add(q, C), rv = n. */
            PirInstId ldid = ctx->fn->values.data[lv].def_inst;
            if (ldid != PIR_INVALID_ID) {
                const PirInst *ld = &ctx->fn->insts.data[ldid];
                if ((ld->op == PIR_OP_ADD || (ld->op == PIR_OP_ADD_OVF_S && ld->results[0] == lv)) &&
                    ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == bits) {
                    uint64_t kc = 0u;
                    PirValueId qv = PIR_INVALID_ID;
                    if (ld->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ld->operands[1], bits, &kc)) {
                        qv = resolve_alias((GvnCtx *)ctx, ld->operands[0].u.val);
                    } else if (ld->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, ld->operands[0], bits, &kc)) {
                        qv = resolve_alias((GvnCtx *)ctx, ld->operands[1].u.val);
                    }
                    if (qv != PIR_INVALID_ID && kc > 0u && kc <= (uint64_t)smax) {
                        bool hs = false, hu = false;
                        uint64_t gap = gvn_query_sym_diff(ctx, rv, qv, bits, &hs, &hu);
                        if (gap > 0u && kc <= gap) {
                            bool strict = (kc < gap);
                            if (hs) {
                                if (cop == PIR_OP_CMP_LT_S && strict) return 1;
                                if (cop == PIR_OP_CMP_LE_S)           return 1;
                                if (cop == PIR_OP_CMP_GE_S && strict) return 0;
                                if (cop == PIR_OP_CMP_GT_S)           return 0;
                            }
                            if (hu) {
                                if (cop == PIR_OP_CMP_LT_U && strict) return 1;
                                if (cop == PIR_OP_CMP_LE_U)           return 1;
                                if (cop == PIR_OP_CMP_GE_U && strict) return 0;
                                if (cop == PIR_OP_CMP_GT_U)           return 0;
                            }
                            if (strict) {
                                if (cop == PIR_OP_CMP_EQ) return 0;
                                if (cop == PIR_OP_CMP_NE) return 1;
                            }
                        }
                    }
                }
            }

            /* Subform 2b: lv = q, rv = sub(n, C) (or add(n, -C) for signed). */
            PirInstId rdid = ctx->fn->values.data[rv].def_inst;
            if (rdid != PIR_INVALID_ID) {
                const PirInst *rd = &ctx->fn->insts.data[rdid];
                uint64_t kc = 0u;
                PirValueId nv = PIR_INVALID_ID;
                bool ok_c = false;
                if ((rd->op == PIR_OP_SUB || (rd->op == PIR_OP_SUB_OVF_S && rd->results[0] == rv)) &&
                    rd->operand_count == 2u && pir_scalar_int_bits(rd->ty) == bits &&
                    rd->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, rd->operands[1], bits, &kc)) {
                    if (kc > 0u && kc <= (uint64_t)smax) {
                        nv = resolve_alias((GvnCtx *)ctx, rd->operands[0].u.val);
                        ok_c = true;
                    }
                }
                if (ok_c && nv != PIR_INVALID_ID) {
                    bool hs = false, hu = false;
                    uint64_t gap = gvn_query_sym_diff(ctx, nv, lv, bits, &hs, &hu);
                    if (gap > 0u && kc <= gap) {
                        bool strict = (kc < gap);
                        if (hs) {
                            if (cop == PIR_OP_CMP_LT_S && strict) return 1;
                            if (cop == PIR_OP_CMP_LE_S)           return 1;
                            if (cop == PIR_OP_CMP_GE_S && strict) return 0;
                            if (cop == PIR_OP_CMP_GT_S)           return 0;
                        }
                        if (hu) {
                            if (cop == PIR_OP_CMP_LT_U && strict) return 1;
                            if (cop == PIR_OP_CMP_LE_U)           return 1;
                            if (cop == PIR_OP_CMP_GE_U && strict) return 0;
                            if (cop == PIR_OP_CMP_GT_U)           return 0;
                        }
                        if (strict) {
                            if (cop == PIR_OP_CMP_EQ) return 0;
                            if (cop == PIR_OP_CMP_NE) return 1;
                        }
                    }
                }
            }
        }
    }
    return -1;
}

/* Fold cmp(add(x, c), x) and cmp(sub(x, c), x) when x +/- c cannot wrap
 * (eliminates carry/borrow checks on legalized multi-word loop counters). */
static int gvn_fold_cmp_add_self(const GvnCtx *ctx, PirOpcode op,
                                 PirOperand lhs, PirOperand rhs, uint32_t bits) {
    if (!ctx->aggressive || bits == 0u || bits > 64u ||
        lhs.kind != PIR_OPER_VAL || rhs.kind != PIR_OPER_VAL) {
        return -1;
    }
    uint64_t umax = pir_mask_bits(bits);
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);

    for (int side = 0; side < 2; ++side) {
        PirValueId av = resolve_alias((GvnCtx *)ctx, (side == 0) ? lhs.u.val : rhs.u.val);
        PirValueId xv = resolve_alias((GvnCtx *)ctx, (side == 0) ? rhs.u.val : lhs.u.val);
        if (av >= ctx->fn->values.len) continue;
        PirInstId did = ctx->fn->values.data[av].def_inst;
        if (did == PIR_INVALID_ID) continue;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->operand_count != 2u || pir_scalar_int_bits(d->ty) != bits) continue;
        bool is_add = (d->op == PIR_OP_ADD || (d->op == PIR_OP_ADD_OVF_S && d->results[0] == av));
        bool is_sub = (d->op == PIR_OP_SUB || (d->op == PIR_OP_SUB_OVF_S && d->results[0] == av));
        if (!is_add && !is_sub) continue;

        uint64_t c = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL &&
            resolve_alias((GvnCtx *)ctx, d->operands[0].u.val) == xv &&
            get_int_const(ctx, d->operands[1], bits, &c)) {
            /* ok */
        } else if (is_add && d->operands[1].kind == PIR_OPER_VAL &&
                   resolve_alias((GvnCtx *)ctx, d->operands[1].u.val) == xv &&
                   get_int_const(ctx, d->operands[0], bits, &c)) {
            /* ok */
        } else {
            continue;
        }
        c &= umax;
        if (c == 0u) continue;

        PirOpcode cop = op;
        if (side == 1 && !pir_cmp_swap(cop, &cop)) continue;

        int64_t xlo = smin, xhi = smax;
        bool has_xr = gvn_get_srange(ctx, pir_op_val(xv, d->ty), bits, &xlo, &xhi);

        /* Unsigned non-wrapping checks (e.g. carry check cmp_ge_u(x + 1, x)). */
        if (cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U ||
            cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_GE_U) {
            bool no_uwrap = ((d->flags & (PIR_FLAG_UNSAFE_U | PIR_FLAG_TRAP_U)) != 0u);
            if (is_add) {
                if (!no_uwrap && has_xr && xlo >= 0 && (uint64_t)xhi <= umax - c) no_uwrap = true;
                if (no_uwrap) {
                    return (cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_GE_U) ? 1 : 0;
                }
            } else {
                if (!no_uwrap && has_xr && xlo >= 0 && (uint64_t)xlo >= c) no_uwrap = true;
                if (no_uwrap) {
                    return (cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U) ? 1 : 0;
                }
            }
            continue;
        }

        /* Signed non-wrapping checks. */
        int64_t sc = pir_sext_bits(c, bits);
        if (is_sub) {
            if (sc == smin) continue;
            sc = -sc;
        }
        if (sc == 0) continue;
        bool no_swrap = ((d->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_TRAP_S)) != 0u);
        if (!no_swrap && has_xr) {
            if (sc > 0 && xhi <= smax - sc) no_swrap = true;
            else if (sc < 0 && sc > smin && xlo >= smin - sc) no_swrap = true;
        }
        if (no_swrap) {
            if (cop == PIR_OP_CMP_EQ) return 0;
            if (cop == PIR_OP_CMP_NE) return 1;
            if (sc > 0) {
                if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) return 1;
                if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S) return 0;
            } else {
                if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S) return 1;
                if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) return 0;
            }
        }
    }
    return -1;
}

static bool gvn_op_signed_le(const GvnCtx *ctx, PirOperand a, PirOperand b,
                             uint32_t bits, bool strict) {
    if (a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
        a.u.val = resolve_alias((GvnCtx *)ctx, a.u.val);
    }
    if (b.kind == PIR_OPER_VAL && b.u.val < ctx->nvals) {
        b.u.val = resolve_alias((GvnCtx *)ctx, b.u.val);
    }
    if (!strict && a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL && a.u.val == b.u.val) {
        return true;
    }
    int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
    gvn_get_srange(ctx, a, bits, &alo, &ahi);
    gvn_get_srange(ctx, b, bits, &blo, &bhi);
    if (strict ? (ahi < blo) : (ahi <= blo)) {
        return true;
    }
    if (a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirOpcode cop = strict ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LE_S;
        if (gvn_query_sym_cmp(ctx, cop, a.u.val, b.u.val, bits) == 1) {
            return true;
        }
    }
    return false;
}

/* Symbolic modular-range compare folding:
 *   If lo <=_s x <=_s hi (for ALL N-bit signed integers, regardless of signed wrap of hi - lo),
 *   then (uintN_t)(x - lo) <=_u (uintN_t)(hi - lo) always holds (and strictly <_u if x <_s hi).
 * Recognizes sub(x, lo) cmp_u sub(hi, lo) with matching lo, and the lo == 0 form x cmp_u hi. */
static int gvn_fold_cmp_mod_range(const GvnCtx *ctx, PirOpcode op,
                                  PirOperand lhs, PirOperand rhs,
                                  PirType ty, uint32_t bits) {
    if (!ctx->aggressive || bits == 0u || bits > 64u) return -1;
    if (op != PIR_OP_CMP_LT_U && op != PIR_OP_CMP_LE_U &&
        op != PIR_OP_CMP_GT_U && op != PIR_OP_CMP_GE_U) {
        return -1;
    }

    for (int form = 0; form < 2; ++form) {
        PirOperand a_op, b_op, lo_op;
        if (form == 0) {
            if (lhs.kind != PIR_OPER_VAL || rhs.kind != PIR_OPER_VAL ||
                lhs.u.val >= ctx->fn->values.len || rhs.u.val >= ctx->fn->values.len) {
                continue;
            }
            PirValueId lv = resolve_alias((GvnCtx *)ctx, lhs.u.val);
            PirValueId rv = resolve_alias((GvnCtx *)ctx, rhs.u.val);
            if (lv >= ctx->fn->values.len || rv >= ctx->fn->values.len) continue;
            PirInstId lid = ctx->fn->values.data[lv].def_inst;
            PirInstId rid = ctx->fn->values.data[rv].def_inst;
            if (lid == PIR_INVALID_ID || rid == PIR_INVALID_ID) continue;
            const PirInst *dl = &ctx->fn->insts.data[lid];
            const PirInst *dr = &ctx->fn->insts.data[rid];
            if (dl->op != PIR_OP_SUB || dr->op != PIR_OP_SUB ||
                dl->operand_count != 2u || dr->operand_count != 2u ||
                !pir_type_eq(dl->ty, ty) || !pir_type_eq(dr->ty, ty)) {
                continue;
            }
            PirOperand lo1 = dl->operands[1];
            PirOperand lo2 = dr->operands[1];
            if (lo1.kind == PIR_OPER_VAL && lo1.u.val < ctx->nvals) {
                lo1.u.val = resolve_alias((GvnCtx *)ctx, lo1.u.val);
            }
            if (lo2.kind == PIR_OPER_VAL && lo2.u.val < ctx->nvals) {
                lo2.u.val = resolve_alias((GvnCtx *)ctx, lo2.u.val);
            }
            bool same_lo = false;
            if (lo1.kind == PIR_OPER_VAL && lo2.kind == PIR_OPER_VAL && lo1.u.val == lo2.u.val) {
                same_lo = true;
            } else {
                uint64_t c1 = 0u, c2 = 0u;
                uint64_t mask = pir_mask_bits(bits);
                if (get_int_const(ctx, lo1, bits, &c1) && get_int_const(ctx, lo2, bits, &c2) &&
                    (c1 & mask) == (c2 & mask)) {
                    same_lo = true;
                }
            }
            if (!same_lo) continue;
            a_op  = dl->operands[0];
            b_op  = dr->operands[0];
            lo_op = (lo1.kind != PIR_OPER_VAL && lo2.kind == PIR_OPER_VAL) ? lo2 : lo1;
        } else {
            a_op  = lhs;
            b_op  = rhs;
            lo_op = pir_op_imm_i(0u, false, ty);
        }

        for (int side = 0; side < 2; ++side) {
            PirOperand x_op  = (side == 0) ? a_op : b_op;
            PirOperand hi_op = (side == 0) ? b_op : a_op;
            PirOpcode cop = op;
            if (side == 1 && !pir_cmp_swap(cop, &cop)) continue;

            if (!gvn_op_signed_le(ctx, lo_op, x_op, bits, false)) continue;

            if ((cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_LE_U) &&
                gvn_op_signed_le(ctx, x_op, hi_op, bits, false)) {
                return (cop == PIR_OP_CMP_LE_U) ? 1 : 0;
            }
            if ((cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_GE_U) &&
                gvn_op_signed_le(ctx, x_op, hi_op, bits, true)) {
                return (cop == PIR_OP_CMP_LT_U) ? 1 : 0;
            }
        }
    }
    return -1;
}

/* 3-bit condition-code lattice for scalar integer compares:
 *   bit 0 (1): EQ, bit 1 (2): LT, bit 2 (4): GT.
 * Signedness class bitmask: 1 = unsigned, 2 = signed, 3 = either (EQ/NE). */
static bool gvn_cmp_to_cc(PirOpcode op, uint32_t *out_mask, uint32_t *out_cls) {
    if (op == PIR_OP_CMP_EQ)        { *out_mask = 1u; *out_cls = 3u; return true; }
    if (op == PIR_OP_CMP_NE)        { *out_mask = 6u; *out_cls = 3u; return true; }
    if (op == PIR_OP_CMP_LT_U)      { *out_mask = 2u; *out_cls = 1u; return true; }
    if (op == PIR_OP_CMP_LE_U)      { *out_mask = 3u; *out_cls = 1u; return true; }
    if (op == PIR_OP_CMP_GT_U)      { *out_mask = 4u; *out_cls = 1u; return true; }
    if (op == PIR_OP_CMP_GE_U)      { *out_mask = 5u; *out_cls = 1u; return true; }
    if (op == PIR_OP_CMP_LT_S)      { *out_mask = 2u; *out_cls = 2u; return true; }
    if (op == PIR_OP_CMP_LE_S)      { *out_mask = 3u; *out_cls = 2u; return true; }
    if (op == PIR_OP_CMP_GT_S)      { *out_mask = 4u; *out_cls = 2u; return true; }
    if (op == PIR_OP_CMP_GE_S)      { *out_mask = 5u; *out_cls = 2u; return true; }
    return false;
}

static bool gvn_cc_to_cmp(uint32_t mask, uint32_t cls, PirOpcode *out_op) {
    if (mask == 1u) { *out_op = PIR_OP_CMP_EQ; return true; }
    if (mask == 6u) { *out_op = PIR_OP_CMP_NE; return true; }
    if (cls == 1u) {
        if (mask == 2u) { *out_op = PIR_OP_CMP_LT_U; return true; }
        if (mask == 3u) { *out_op = PIR_OP_CMP_LE_U; return true; }
        if (mask == 4u) { *out_op = PIR_OP_CMP_GT_U; return true; }
        if (mask == 5u) { *out_op = PIR_OP_CMP_GE_U; return true; }
    } else if (cls == 2u) {
        if (mask == 2u) { *out_op = PIR_OP_CMP_LT_S; return true; }
        if (mask == 3u) { *out_op = PIR_OP_CMP_LE_S; return true; }
        if (mask == 4u) { *out_op = PIR_OP_CMP_GT_S; return true; }
        if (mask == 5u) { *out_op = PIR_OP_CMP_GE_S; return true; }
    }
    return false;
}

static bool gvn_match_same_cmp_pair(GvnCtx *ctx, const PirInst *c1, const PirInst *c2,
                                    uint32_t *out_m1, uint32_t *out_m2, uint32_t *out_cls,
                                    PirOperand *out_x, PirOperand *out_y, PirType *out_ty) {
    if (c1->operand_count != 2u || c2->operand_count != 2u || !pir_type_eq(c1->ty, c2->ty)) {
        return false;
    }
    if ((c1->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        (c2->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint32_t cbits = pir_scalar_int_bits(c1->ty);
    if (cbits == 0u || cbits > 64u) return false;

    uint32_t m1 = 0u, cls1 = 0u, m2 = 0u, cls2 = 0u;
    if (!gvn_cmp_to_cc(c1->op, &m1, &cls1)) return false;

    PirOpcode op2 = c2->op;
    if (gvn_same_int_op(ctx, c1->operands[0], c2->operands[0], cbits) &&
        gvn_same_int_op(ctx, c1->operands[1], c2->operands[1], cbits)) {
        /* same order */
    } else if (gvn_same_int_op(ctx, c1->operands[0], c2->operands[1], cbits) &&
               gvn_same_int_op(ctx, c1->operands[1], c2->operands[0], cbits) &&
               pir_cmp_swap(c2->op, &op2)) {
        /* swapped order */
    } else {
        return false;
    }
    if (!gvn_cmp_to_cc(op2, &m2, &cls2)) return false;
    uint32_t cls = cls1 & cls2;
    if (cls == 0u) return false;

    PirOperand x_op = c1->operands[0];
    PirOperand y_op = c1->operands[1];
    if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
        x_op.u.val = resolve_alias(ctx, x_op.u.val);
    }
    if (y_op.kind == PIR_OPER_VAL && y_op.u.val < ctx->nvals) {
        y_op.u.val = resolve_alias(ctx, y_op.u.val);
    }
    *out_m1  = m1;
    *out_m2  = m2;
    *out_cls = cls;
    *out_x   = x_op;
    *out_y   = y_op;
    *out_ty  = c1->ty;
    return true;
}

/* Extract a boolean compare arm from a spaceship select:
 *   c2 / zext(c2) / sext(c2)           -> (v1 = 1,  v0 = 0)
 *   neg(c2|zext|sext) / sub(0, ...)    -> (v1 = -1, v0 = 0) */
static bool gvn_extract_spaceship_arm(GvnCtx *ctx, PirOperand arm, PirType sel_ty, uint32_t cbits,
                                      PirValueId *out_c2v, uint64_t *out_v1, uint64_t *out_v0) {
    if (arm.kind != PIR_OPER_VAL || arm.u.val >= ctx->nvals) return false;
    PirValueId av = resolve_alias(ctx, arm.u.val);
    PirInstId aid = ctx->fn->values.data[av].def_inst;
    if (aid == PIR_INVALID_ID) return false;
    const PirInst *ai = &ctx->fn->insts.data[aid];
    bool negated = false;

    if (ai->op == PIR_OP_NEG && ai->operand_count == 1u &&
        pir_type_eq(ai->ty, sel_ty) && !has_trap_ovf_flag(ai->flags) &&
        (ai->flags & PIR_FLAG_TRAP) == 0u &&
        ai->operands[0].kind == PIR_OPER_VAL && ai->operands[0].u.val < ctx->nvals) {
        av = resolve_alias(ctx, ai->operands[0].u.val);
        aid = ctx->fn->values.data[av].def_inst;
        if (aid == PIR_INVALID_ID) return false;
        ai = &ctx->fn->insts.data[aid];
        negated = true;
    } else if (ai->op == PIR_OP_SUB && ai->operand_count == 2u &&
               pir_type_eq(ai->ty, sel_ty) && !has_trap_ovf_flag(ai->flags) &&
               (ai->flags & PIR_FLAG_TRAP) == 0u &&
               ai->operands[1].kind == PIR_OPER_VAL && ai->operands[1].u.val < ctx->nvals) {
        uint64_t z0 = 1u;
        if (get_int_const(ctx, ai->operands[0], cbits, &z0) && z0 == 0u) {
            av = resolve_alias(ctx, ai->operands[1].u.val);
            aid = ctx->fn->values.data[av].def_inst;
            if (aid == PIR_INVALID_ID) return false;
            ai = &ctx->fn->insts.data[aid];
            negated = true;
        }
    }

    if ((ai->op == PIR_OP_ZEXT || ai->op == PIR_OP_SEXT) && ai->operand_count == 1u &&
        pir_type_eq(ai->ty, sel_ty) &&
        ai->operands[0].kind == PIR_OPER_VAL && ai->operands[0].u.val < ctx->nvals) {
        av = resolve_alias(ctx, ai->operands[0].u.val);
        aid = ctx->fn->values.data[av].def_inst;
        if (aid == PIR_INVALID_ID) return false;
        ai = &ctx->fn->insts.data[aid];
    } else if (cbits != 8u) {
        return false;
    }

    uint32_t m_chk = 0u, cls_chk = 0u;
    if (!gvn_cmp_to_cc(ai->op, &m_chk, &cls_chk)) return false;
    *out_c2v = av;
    *out_v1  = negated ? pir_mask_bits(cbits) : UINT64_C(1);
    *out_v0  = UINT64_C(0);
    return true;
}

/* Match mul(div_u/s(x, C), C) (with single-use mul and div, non-trapping, matching cand_x). */
static bool gvn_match_mul_div_const(GvnCtx *ctx, PirValueId mul_v, PirOperand cand_x,
                                    PirType ty, uint32_t cbits,
                                    PirOperand *out_x, uint64_t *out_c,
                                    bool *out_signed, PirValueId *out_div_v) {
    if (mul_v >= ctx->nvals || ctx->use_counts[mul_v] != 1u) return false;
    PirInstId mdid = ctx->fn->values.data[mul_v].def_inst;
    if (mdid == PIR_INVALID_ID) return false;
    const PirInst *md = &ctx->fn->insts.data[mdid];
    if (md->op != PIR_OP_MUL || md->operand_count != 2u || !pir_type_eq(md->ty, ty) ||
        has_trap_ovf_flag(md->flags) || (md->flags & PIR_FLAG_TRAP) != 0u) {
        return false;
    }
    PirValueId div_v = PIR_INVALID_ID;
    uint64_t mc = 0u;
    if (md->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, md->operands[1], cbits, &mc)) {
        div_v = resolve_alias(ctx, md->operands[0].u.val);
    } else if (md->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, md->operands[0], cbits, &mc)) {
        div_v = resolve_alias(ctx, md->operands[1].u.val);
    }
    if (div_v == PIR_INVALID_ID || div_v >= ctx->nvals || ctx->use_counts[div_v] != 1u) return false;
    PirInstId ddid = ctx->fn->values.data[div_v].def_inst;
    if (ddid == PIR_INVALID_ID) return false;
    const PirInst *dd = &ctx->fn->insts.data[ddid];
    uint64_t dc = 0u;
    if ((dd->op != PIR_OP_DIV_U && dd->op != PIR_OP_DIV_S) ||
        dd->operand_count != 2u || !pir_type_eq(dd->ty, ty) ||
        (dd->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        dd->operands[0].kind != PIR_OPER_VAL ||
        !gvn_same_int_op(ctx, cand_x, dd->operands[0], cbits) ||
        !get_int_const(ctx, dd->operands[1], cbits, &dc) ||
        (dc & pir_mask_bits(cbits)) != (mc & pir_mask_bits(cbits))) {
        return false;
    }
    *out_x      = dd->operands[0];
    *out_c      = dc;
    *out_signed = (dd->op == PIR_OP_DIV_S);
    *out_div_v  = div_v;
    return true;
}

/* Granlund-Montgomery exact divisibility test (single low-word MUL, no mul_wide):
 *   x % C == 0 / != 0  (and x == (x / C) * C)
 *   Unsigned: rotr(x * m, k) <= floor((2^W - 1) / d)
 *   Signed:   rotr(x * m + a, k) <= 2 * floor((2^(W-1) - 1) / d)
 * Returns true if `iid` was rewritten in place (caller should return false from gvn_fold_cmp). */
static bool gvn_try_fold_cmp_divisible(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                       PirInstId iid, uint32_t cbits) {
    if (!ctx->aggressive || !ctx->use_counts || !ctx->target) return false;
    if (cbits != 8u && cbits != 16u && cbits != 32u && cbits != 64u) return false;
    if (!pir_target_has_hw_mul32(ctx->target)) return false;
    if (cbits == 64u && ctx->target->caps.max_int_bits < 64u) return false;

    const PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_CMP_EQ && ins->op != PIR_OP_CMP_NE) return false;
    PirType ty = ins->ty;
    bool is_eq = (ins->op == PIR_OP_CMP_EQ);

    PirOperand x_op;
    memset(&x_op, 0, sizeof(x_op));
    uint64_t c_raw = 0u;
    bool is_signed = false;
    bool matched   = false;
    PirValueId dead_v[3] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
    uint32_t dead_n = 0u;

    /* Pattern A: cmp_eq/ne(rem_u/s(x, C), 0) or cmp_eq/ne(sub(x, mul(div_u/s(x, C), C)), 0) */
    uint64_t zc = 1u;
    PirValueId rem_v = PIR_INVALID_ID;
    if (ins->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[1], cbits, &zc) && zc == 0u) {
        rem_v = resolve_alias(ctx, ins->operands[0].u.val);
    } else if (ins->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[0], cbits, &zc) && zc == 0u) {
        rem_v = resolve_alias(ctx, ins->operands[1].u.val);
    }
    if (rem_v != PIR_INVALID_ID && rem_v < ctx->nvals && ctx->use_counts[rem_v] == 1u) {
        PirInstId rdid = ctx->fn->values.data[rem_v].def_inst;
        if (rdid != PIR_INVALID_ID) {
            const PirInst *rd = &ctx->fn->insts.data[rdid];
            if ((rd->op == PIR_OP_REM_U || rd->op == PIR_OP_REM_S) &&
                rd->operand_count == 2u && pir_type_eq(rd->ty, ty) &&
                (rd->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                rd->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, rd->operands[1], cbits, &c_raw)) {
                x_op      = rd->operands[0];
                is_signed = (rd->op == PIR_OP_REM_S);
                dead_v[dead_n++] = rem_v;
                matched   = true;
            } else if (rd->op == PIR_OP_SUB && rd->operand_count == 2u && pir_type_eq(rd->ty, ty) &&
                       !has_trap_ovf_flag(rd->flags) && (rd->flags & PIR_FLAG_TRAP) == 0u &&
                       rd->operands[0].kind == PIR_OPER_VAL &&
                       rd->operands[1].kind == PIR_OPER_VAL) {
                PirValueId mul_v = resolve_alias(ctx, rd->operands[1].u.val);
                PirValueId div_v = PIR_INVALID_ID;
                if (gvn_match_mul_div_const(ctx, mul_v, rd->operands[0], ty, cbits,
                                            &x_op, &c_raw, &is_signed, &div_v)) {
                    dead_v[dead_n++] = rem_v;
                    dead_v[dead_n++] = mul_v;
                    dead_v[dead_n++] = div_v;
                    matched = true;
                }
            }
        }
    }

    /* Pattern B: cmp_eq/ne(x, mul(div_u/s(x, C), C)) (both operand orders) */
    if (!matched && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL) {
        for (int side = 0; side < 2 && !matched; ++side) {
            PirValueId mul_v = resolve_alias(ctx, ins->operands[1 - side].u.val);
            PirValueId div_v = PIR_INVALID_ID;
            if (gvn_match_mul_div_const(ctx, mul_v, ins->operands[side], ty, cbits,
                                        &x_op, &c_raw, &is_signed, &div_v)) {
                dead_v[dead_n++] = mul_v;
                dead_v[dead_n++] = div_v;
                matched = true;
            }
        }
    }
    if (!matched) return false;

    uint64_t mask = pir_mask_bits(cbits);
    uint64_t c_u  = c_raw & mask;
    if (c_u == 0u) return false;
    uint64_t d = c_u;
    if (is_signed) {
        int64_t c_s = pir_sext_bits(c_u, cbits);
        if (c_s == gvn_smin(cbits)) return false;
        d = (c_s < 0) ? (uint64_t)(-c_s) : (uint64_t)c_s;
        d &= mask;
    }
    if (d <= 1u || (d & (d - 1u)) == 0u) return false;

    uint32_t k = 0u;
    uint64_t d0 = d;
    while ((d0 & 1u) == 0u) {
        d0 >>= 1u;
        k++;
    }
    uint64_t inv = d0;
    for (int it = 0; it < 5; ++it) {
        inv = (inv * (UINT64_C(2) - inv * d0)) & mask;
    }
    if (((inv * d0) & mask) != 1u) return false;

    uint64_t a_add = 0u;
    uint64_t max_q = 0u;
    if (!is_signed) {
        max_q = mask / d;
    } else {
        uint64_t smax  = mask >> 1u;
        uint64_t q_max = smax / d;
        a_add = (q_max << k) & mask;
        max_q = (q_max * 2u) & mask;
    }

    if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
        x_op.u.val = resolve_alias(ctx, x_op.u.val);
    }
    x_op.type = ty;
    uint32_t sline = ins->src_line;
    uint32_t sloc  = ins->loc_idx;

    PirValueId mv = gvn_emit_const_before(ctx, blk_id, j_io, ty, inv, sline, sloc, "dvm");
    PirValueId q  = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ty, ty, PIR_FLAG_NONE,
                                        x_op, pir_op_val(mv, ty), sline, sloc, "dvq");
    if (is_signed) {
        PirValueId av = gvn_emit_const_before(ctx, blk_id, j_io, ty, a_add, sline, sloc, "dva");
        q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ty, ty, PIR_FLAG_NONE,
                                pir_op_val(q, ty), pir_op_val(av, ty), sline, sloc, "dvqa");
    }
    if (k > 0u) {
        bool native_rot = ctx->target->caps.has_hw_rot &&
                          ((cbits == 32u || cbits == 64u) ||
                           (ctx->target->caps.max_int_bits == 16u && (cbits == 8u || cbits == 16u)));
        if (native_rot) {
            q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ROTR, ty, ty, PIR_FLAG_NONE,
                                    pir_op_val(q, ty), pir_op_imm_i(k, false, ty),
                                    sline, sloc, "dvr");
        } else {
            PirValueId rlo = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                                 pir_op_val(q, ty), pir_op_imm_i(k, false, ty),
                                                 sline, sloc, "dvrl");
            PirValueId rhi = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                                 pir_op_val(q, ty), pir_op_imm_i(cbits - k, false, ty),
                                                 sline, sloc, "dvrh");
            q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR, ty, ty, PIR_FLAG_NONE,
                                    pir_op_val(rlo, ty), pir_op_val(rhi, ty),
                                    sline, sloc, "dvr");
        }
    }
    PirValueId mqv = gvn_emit_const_before(ctx, blk_id, j_io, ty, max_q, sline, sloc, "dvlim");

    PirInst *rw = &ctx->fn->insts.data[iid];
    rw->op          = is_eq ? PIR_OP_CMP_LE_U : PIR_OP_CMP_GT_U;
    rw->flags       = PIR_FLAG_NONE;
    rw->operands[0] = pir_op_val(q, ty);
    rw->operands[1] = pir_op_val(mqv, ty);
    ctx->changed    = true;
    for (uint32_t di = 0u; di < dead_n; ++di) {
        if (dead_v[di] < ctx->nvals && ctx->use_counts[dead_v[di]] > 0u) {
            ctx->use_counts[dead_v[di]]--;
        }
    }
    if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
        ctx->use_counts[x_op.u.val]++;
    }
    return true;
}

static bool gvn_fold_cmp(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                         PirInstId iid, PirValueId res) {
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->operand_count != 2u || ins->ty.kind != PIR_TYPE_SCALAR) return false;
    uint32_t cbits = pir_scalar_int_bits(ins->ty);
    if (cbits == 0u) return false;
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);

    /* Interval / type-bound / symbolic compare folding. */
    if (cbits <= 64u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        gvn_get_srange(ctx, ins->operands[0], cbits, &alo, &ahi);
        gvn_get_srange(ctx, ins->operands[1], cbits, &blo, &bhi);
        int fold = -1;
        if (ins->op == PIR_OP_CMP_LT_S)      { if (ahi < blo) fold = 1; else if (alo >= bhi) fold = 0; }
        else if (ins->op == PIR_OP_CMP_LE_S) { if (ahi <= blo) fold = 1; else if (alo > bhi) fold = 0; }
        else if (ins->op == PIR_OP_CMP_GT_S) { if (alo > bhi) fold = 1; else if (ahi <= blo) fold = 0; }
        else if (ins->op == PIR_OP_CMP_GE_S) { if (alo >= bhi) fold = 1; else if (ahi < blo) fold = 0; }
        else if (ins->op == PIR_OP_CMP_EQ) {
            if (ahi < blo || bhi < alo) fold = 0;
            else if (alo == ahi && blo == bhi && alo == blo) fold = 1;
        } else if (ins->op == PIR_OP_CMP_NE) {
            if (ahi < blo || bhi < alo) fold = 1;
            else if (alo == ahi && blo == bhi && alo == blo) fold = 0;
        } else if (ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                   ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U) {
            uint64_t umax = pir_mask_bits(cbits), uval = 0u;
            if (get_int_const(ctx, ins->operands[1], cbits, &uval) && uval == umax) {
                if (ins->op == PIR_OP_CMP_GT_U) fold = 0;
                else if (ins->op == PIR_OP_CMP_LE_U) fold = 1;
            } else if (get_int_const(ctx, ins->operands[0], cbits, &uval) && uval == umax) {
                if (ins->op == PIR_OP_CMP_LT_U) fold = 0;
                else if (ins->op == PIR_OP_CMP_GE_U) fold = 1;
            }
            if (fold < 0 && alo >= 0 && blo >= 0) {
                if (ins->op == PIR_OP_CMP_LT_U) { if (ahi < blo) fold = 1; else if (alo >= bhi) fold = 0; }
                if (ins->op == PIR_OP_CMP_LE_U) { if (ahi <= blo) fold = 1; else if (alo > bhi) fold = 0; }
                if (ins->op == PIR_OP_CMP_GT_U) { if (alo > bhi) fold = 1; else if (ahi <= blo) fold = 0; }
                if (ins->op == PIR_OP_CMP_GE_U) { if (alo >= bhi) fold = 1; else if (ahi < blo) fold = 0; }
            }
        }
        if (fold < 0 && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL) {
            fold = gvn_query_sym_cmp(ctx, ins->op, ins->operands[0].u.val, ins->operands[1].u.val, cbits);
        }
        if (fold < 0) {
            fold = gvn_fold_cmp_sym_diff(ctx, ins->op, ins->operands[0], ins->operands[1], cbits);
        }
        if (fold < 0) {
            fold = gvn_fold_cmp_add_self(ctx, ins->op, ins->operands[0], ins->operands[1], cbits);
        }
        if (fold < 0) {
            fold = gvn_fold_cmp_mod_range(ctx, ins->op, ins->operands[0], ins->operands[1],
                                          ins->ty, cbits);
        }
        if (fold >= 0) {
            rewrite_to_const_int(ctx, ins, (uint64_t)fold, i8_ty);
            return true;
        }
        /* On 64-bit targets where unsigned i32 compares require explicit zero-extension,
         * canonicalize cmp_*_u.i32(nonneg, nonneg) -> cmp_*_s.i32 (exact for [0, INT32_MAX]). */
        if (cbits == 32u && gvn_prefer_signed_i32_cmp(ctx->target) &&
            (ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
             ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U)) {
            bool a_nn = (alo >= 0) ||
                        (((gvn_known_zero_bits_op(ctx, ins->operands[0], 32u, 0) >> 31u) & 1u) != 0u);
            bool b_nn = (blo >= 0) ||
                        (((gvn_known_zero_bits_op(ctx, ins->operands[1], 32u, 0) >> 31u) & 1u) != 0u);
            if (a_nn && b_nn) {
                ins->op = (ins->op == PIR_OP_CMP_LT_U) ? PIR_OP_CMP_LT_S
                        : (ins->op == PIR_OP_CMP_LE_U) ? PIR_OP_CMP_LE_S
                        : (ins->op == PIR_OP_CMP_GT_U) ? PIR_OP_CMP_GT_S
                        : PIR_OP_CMP_GE_S;
            }
        }
    }

    /* Fold & narrow cmp(sext/zext(x), C) where x is a narrower scalar integer (i8/i16/i32).
     * Out-of-range constants fold directly to 0/1; in-range constants narrow to x's width
     * when profitable (eliminating redundant sext/zext extensions). */
    if (cbits > 8u && cbits <= 64u) {
        PirOpcode ext_cmp_op = ins->op;
        PirValueId ext_v = PIR_INVALID_ID;
        uint64_t ext_c = 0u;
        bool have_ext_cmp = false;
        if (ins->operands[0].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[1], cbits, &ext_c)) {
            ext_v = resolve_alias(ctx, ins->operands[0].u.val);
            have_ext_cmp = true;
        } else if (ins->operands[1].kind == PIR_OPER_VAL &&
                   get_int_const(ctx, ins->operands[0], cbits, &ext_c) &&
                   pir_cmp_swap(ext_cmp_op, &ext_cmp_op)) {
            ext_v = resolve_alias(ctx, ins->operands[1].u.val);
            have_ext_cmp = true;
        }
        if (have_ext_cmp && ext_v < ctx->fn->values.len) {
            PirInstId edid = ctx->fn->values.data[ext_v].def_inst;
            if (edid != PIR_INVALID_ID && edid < ctx->fn->insts.len) {
                const PirInst *ext_ins = &ctx->fn->insts.data[edid];
                if ((ext_ins->op == PIR_OP_SEXT || ext_ins->op == PIR_OP_ZEXT) &&
                    ext_ins->operand_count == 1u &&
                    ext_ins->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId x_v = resolve_alias(ctx, ext_ins->operands[0].u.val);
                    if (x_v < ctx->fn->values.len) {
                        PirType x_ty = ctx->fn->values.data[x_v].type;
                        uint32_t sbits = pir_scalar_int_bits(x_ty);
                        if (sbits > 0u && sbits < cbits) {
                            uint64_t cmask = pir_mask_bits(cbits);
                            uint64_t smask = pir_mask_bits(sbits);
                            uint64_t cu    = ext_c & cmask;
                            int64_t  cs    = pir_sext_bits(cu, cbits);
                            int64_t  xsmin = gvn_smin(sbits);
                            int64_t  xsmax = gvn_smax(sbits);
                            bool single_use = (!ctx->use_counts || ext_v >= ctx->init_nvals ||
                                               ctx->use_counts[ext_v] <= 1u);
                            bool small_ptr  = (ctx->target != NULL && ctx->target->ptr_bytes <= 2u);
                            bool x_is_load = false;
                            bool x_is_zext = false;
                            PirInstId xdid = ctx->fn->values.data[x_v].def_inst;
                            if (xdid != PIR_INVALID_ID && xdid < ctx->fn->insts.len) {
                                PirOpcode xop = ctx->fn->insts.data[xdid].op;
                                if (xop == PIR_OP_LOAD) x_is_load = true;
                                else if (xop == PIR_OP_ZEXT) x_is_zext = true;
                            }

                            if (ext_ins->op == PIR_OP_SEXT) {
                                if (cs < xsmin) {
                                    if (ext_cmp_op == PIR_OP_CMP_EQ ||
                                        ext_cmp_op == PIR_OP_CMP_LT_S ||
                                        ext_cmp_op == PIR_OP_CMP_LE_S) {
                                        rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                        return true;
                                    }
                                    if (ext_cmp_op == PIR_OP_CMP_NE ||
                                        ext_cmp_op == PIR_OP_CMP_GT_S ||
                                        ext_cmp_op == PIR_OP_CMP_GE_S) {
                                        rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                        return true;
                                    }
                                } else if (cs > xsmax) {
                                    if (ext_cmp_op == PIR_OP_CMP_EQ ||
                                        ext_cmp_op == PIR_OP_CMP_GT_S ||
                                        ext_cmp_op == PIR_OP_CMP_GE_S) {
                                        rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                        return true;
                                    }
                                    if (ext_cmp_op == PIR_OP_CMP_NE ||
                                        ext_cmp_op == PIR_OP_CMP_LT_S ||
                                        ext_cmp_op == PIR_OP_CMP_LE_S) {
                                        rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                        return true;
                                    }
                                } else {
                                    /* cs in [xsmin, xsmax]: boundary tautologies first. */
                                    if (cs == xsmin) {
                                        if (ext_cmp_op == PIR_OP_CMP_LT_S) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_GE_S) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_LE_S) ext_cmp_op = PIR_OP_CMP_EQ;
                                        else if (ext_cmp_op == PIR_OP_CMP_GT_S) ext_cmp_op = PIR_OP_CMP_NE;
                                    } else if (cs == xsmax) {
                                        if (ext_cmp_op == PIR_OP_CMP_GT_S) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_LE_S) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_GE_S) ext_cmp_op = PIR_OP_CMP_EQ;
                                        else if (ext_cmp_op == PIR_OP_CMP_LT_S) ext_cmp_op = PIR_OP_CMP_NE;
                                    }
                                    bool is_eq_ne = (ext_cmp_op == PIR_OP_CMP_EQ ||
                                                     ext_cmp_op == PIR_OP_CMP_NE);
                                    bool is_scmp  = (ext_cmp_op == PIR_OP_CMP_LT_S ||
                                                     ext_cmp_op == PIR_OP_CMP_LE_S ||
                                                     ext_cmp_op == PIR_OP_CMP_GT_S ||
                                                     ext_cmp_op == PIR_OP_CMP_GE_S);
                                    bool want_narrow = false;
                                    if (is_eq_ne) {
                                        want_narrow = (sbits == 32u || small_ptr ||
                                                       (single_use && x_is_zext && !x_is_load));
                                    } else if (is_scmp) {
                                        want_narrow = (sbits == 32u || small_ptr);
                                    }
                                    if (want_narrow) {
                                        ins->op          = ext_cmp_op;
                                        ins->ty          = x_ty;
                                        ins->operands[0] = pir_op_val(x_v, x_ty);
                                        ins->operands[1] = make_canon_imm(cu & smask, sbits, x_ty);
                                        cbits            = sbits;
                                        ctx->changed     = true;
                                    }
                                }
                            } else { /* PIR_OP_ZEXT */
                                if (cu > smask) {
                                    if (ext_cmp_op == PIR_OP_CMP_EQ ||
                                        ext_cmp_op == PIR_OP_CMP_GT_U ||
                                        ext_cmp_op == PIR_OP_CMP_GE_U) {
                                        rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                        return true;
                                    }
                                    if (ext_cmp_op == PIR_OP_CMP_NE ||
                                        ext_cmp_op == PIR_OP_CMP_LT_U ||
                                        ext_cmp_op == PIR_OP_CMP_LE_U) {
                                        rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                        return true;
                                    }
                                    if (cs < 0) {
                                        if (ext_cmp_op == PIR_OP_CMP_LT_S ||
                                            ext_cmp_op == PIR_OP_CMP_LE_S) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_GT_S ||
                                            ext_cmp_op == PIR_OP_CMP_GE_S) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                    } else {
                                        if (ext_cmp_op == PIR_OP_CMP_LT_S ||
                                            ext_cmp_op == PIR_OP_CMP_LE_S) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                        if (ext_cmp_op == PIR_OP_CMP_GT_S ||
                                            ext_cmp_op == PIR_OP_CMP_GE_S) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                    }
                                } else {
                                    /* cu in [0, smask]: signed & unsigned wide compares map to
                                     * exact unsigned compares at sbits! */
                                    PirOpcode uop = ext_cmp_op;
                                    if (uop == PIR_OP_CMP_LT_S)      uop = PIR_OP_CMP_LT_U;
                                    else if (uop == PIR_OP_CMP_LE_S) uop = PIR_OP_CMP_LE_U;
                                    else if (uop == PIR_OP_CMP_GT_S) uop = PIR_OP_CMP_GT_U;
                                    else if (uop == PIR_OP_CMP_GE_S) uop = PIR_OP_CMP_GE_U;

                                    if (cu == 0u) {
                                        if (uop == PIR_OP_CMP_LT_U) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                        if (uop == PIR_OP_CMP_GE_U) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                        if (uop == PIR_OP_CMP_LE_U)      uop = PIR_OP_CMP_EQ;
                                        else if (uop == PIR_OP_CMP_GT_U) uop = PIR_OP_CMP_NE;
                                    } else if (cu == smask) {
                                        if (uop == PIR_OP_CMP_GT_U) {
                                            rewrite_to_const_int(ctx, ins, 0u, i8_ty);
                                            return true;
                                        }
                                        if (uop == PIR_OP_CMP_LE_U) {
                                            rewrite_to_const_int(ctx, ins, 1u, i8_ty);
                                            return true;
                                        }
                                        if (uop == PIR_OP_CMP_GE_U)      uop = PIR_OP_CMP_EQ;
                                        else if (uop == PIR_OP_CMP_LT_U) uop = PIR_OP_CMP_NE;
                                    }
                                    bool is_eq_ne = (uop == PIR_OP_CMP_EQ || uop == PIR_OP_CMP_NE);
                                    bool want_narrow = false;
                                    if (sbits == 32u) {
                                        want_narrow = is_eq_ne || single_use ||
                                                      !gvn_prefer_signed_i32_cmp(ctx->target);
                                    } else {
                                        want_narrow = small_ptr;
                                    }
                                    if (want_narrow) {
                                        ins->op          = uop;
                                        ins->ty          = x_ty;
                                        ins->operands[0] = pir_op_val(x_v, x_ty);
                                        ins->operands[1] = make_canon_imm(cu & smask, sbits, x_ty);
                                        cbits            = sbits;
                                        ctx->changed     = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Sign-bit compare through XOR with constant:
     * (x ^ C) < 0 -> x < 0 (if sign bit of C is 0) or x >= 0 (if sign bit of C is 1);
     * (x ^ C) >= 0 -> x >= 0 (if sign bit of C is 0) or x < 0 (if sign bit of C is 1). */
    if ((ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_GE_S) && cbits > 1u) {
        uint64_t zc = 0u;
        if (get_int_const(ctx, ins->operands[1], cbits, &zc) && zc == 0u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
            PirValueId xv = resolve_alias(ctx, ins->operands[0].u.val);
            PirInstId xid = ctx->fn->values.data[xv].def_inst;
            if (xid != PIR_INVALID_ID) {
                const PirInst *xd = &ctx->fn->insts.data[xid];
                uint64_t sign_bit = UINT64_C(1) << (cbits - 1u);
                uint64_t xc = 0u;
                if (xd->op == PIR_OP_XOR && xd->operand_count == 2u) {
                    PirOperand x_other;
                    bool found_xc = false;
                    if (get_int_const(ctx, xd->operands[1], cbits, &xc)) {
                        x_other = xd->operands[0];
                        found_xc = true;
                    } else if (get_int_const(ctx, xd->operands[0], cbits, &xc)) {
                        x_other = xd->operands[1];
                        found_xc = true;
                    }
                    if (found_xc) {
                        if (x_other.kind == PIR_OPER_VAL && x_other.u.val < ctx->nvals) {
                            x_other.u.val = resolve_alias(ctx, x_other.u.val);
                        }
                        ins->operands[0] = x_other;
                        if ((xc & sign_bit) != 0u) {
                            ins->op = (ins->op == PIR_OP_CMP_LT_S) ? PIR_OP_CMP_GE_S : PIR_OP_CMP_LT_S;
                        }
                        ctx->changed = true;
                    }
                }
            }
        }
    }

    /* Signed-zero compare folding for provably non-negative operands (MSB known 0). */
    if ((ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LE_S ||
         ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GE_S) && cbits > 1u) {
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

    /* Unsigned-zero and known-bounds compare folding. */
    if (ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
        ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U) {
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
        } else {
            uint64_t cmask = pir_mask_bits(cbits);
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

    /* Fold cmp(select(c, K1, K2), K) and 3-way cmp(select(c1, K1, select(c2, K2, K3)), K). */
    {
        PirOpcode cmp_op = ins->op;
        PirOperand sel_op;
        uint64_t rhs_k = 0u;
        bool ok_cmp = false;
        if (ins->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[1], cbits, &rhs_k)) {
            sel_op = ins->operands[0];
            ok_cmp = true;
        } else if (ins->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[0], cbits, &rhs_k)) {
            PirOpcode sw;
            if (pir_cmp_swap(cmp_op, &sw)) {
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
                    if (pir_eval_int_cmp_u64(cmp_op, k1, rhs_k, cbits, &r1) &&
                        pir_eval_int_cmp_u64(cmp_op, k2, rhs_k, cbits, &r2)) {
                        if (r1 == r2) {
                            rewrite_to_const_int(ctx, ins, r1, i8_ty);
                            return true;
                        }
                        if (r1 == 1u && r2 == 0u) {
                            gvn_set_alias(ctx, res, c1_op.u.val);
                            return true;
                        }
                        if (r1 == 0u && r2 == 1u) {
                            gvn_rewrite_bool_not(ctx, ins, c1_op.u.val);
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
                            pir_eval_int_cmp_u64(cmp_op, k1, rhs_k, cbits, &r1) &&
                            pir_eval_int_cmp_u64(cmp_op, k2a, rhs_k, cbits, &r2a) &&
                            pir_eval_int_cmp_u64(cmp_op, k2b, rhs_k, cbits, &r2b)) {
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
                                    gvn_set_alias(ctx, res, pick_v);
                                    return true;
                                }
                                gvn_rewrite_bool_not(ctx, ins, pick_v);
                                return false;
                            }
                        }
                    }
                }
                /* Spaceship select compare folding via 3-bit CC lattice:
                 *   cmp(select(c1, -1, zext(c2)), K) / select(c1, 1, neg(zext(c2)))
                 *   (and swapped arms) for K in {-1, 0, 1} when c1, c2 compare the same (x, y). */
                if (ctx->aggressive && c1_bool && cbits >= 8u && cbits <= 64u &&
                    (has_k1 != has_k2)) {
                    int64_t sp_ks = pir_sext_bits(rhs_k, cbits);
                    if (sp_ks >= -1 && sp_ks <= 1) {
                        PirInstId sp_c1d = ctx->fn->values.data[c1_op.u.val].def_inst;
                        PirValueId sp_c2v = PIR_INVALID_ID;
                        uint64_t sp_v1 = 0u, sp_v0 = 0u;
                        PirOperand sp_dyn = has_k1 ? sel->operands[2] : sel->operands[1];
                        uint64_t sp_kc    = has_k1 ? k1 : k2;
                        if (sp_c1d != PIR_INVALID_ID &&
                            gvn_extract_spaceship_arm(ctx, sp_dyn, ins->ty, cbits,
                                                      &sp_c2v, &sp_v1, &sp_v0)) {
                            PirInstId sp_c2d = ctx->fn->values.data[sp_c2v].def_inst;
                            uint32_t sp_m1 = 0u, sp_m2 = 0u, sp_cls = 0u;
                            PirOperand sp_x, sp_y;
                            PirType sp_ty;
                            if (sp_c2d != PIR_INVALID_ID &&
                                gvn_match_same_cmp_pair(ctx,
                                                        &ctx->fn->insts.data[sp_c1d],
                                                        &ctx->fn->insts.data[sp_c2d],
                                                        &sp_m1, &sp_m2, &sp_cls,
                                                        &sp_x, &sp_y, &sp_ty)) {
                                uint32_t sp_rmask = 0u;
                                bool sp_eval_ok = true;
                                for (uint32_t sp_bit = 1u; sp_bit <= 4u; sp_bit <<= 1u) {
                                    bool t1 = ((sp_m1 & sp_bit) != 0u);
                                    bool t2 = ((sp_m2 & sp_bit) != 0u);
                                    uint64_t dyn_val = t2 ? sp_v1 : sp_v0;
                                    uint64_t sval = has_k1 ? (t1 ? sp_kc : dyn_val)
                                                           : (t1 ? dyn_val : sp_kc);
                                    uint64_t out_r = 0u;
                                    if (!pir_eval_int_cmp_u64(cmp_op, sval, rhs_k, cbits, &out_r)) {
                                        sp_eval_ok = false;
                                        break;
                                    }
                                    if (out_r != 0u) sp_rmask |= sp_bit;
                                }
                                if (sp_eval_ok) {
                                    if (sp_rmask == 0u || sp_rmask == 7u) {
                                        rewrite_to_const_int(ctx, ins, (sp_rmask == 7u) ? 1u : 0u, i8_ty);
                                        return true;
                                    }
                                    if (sp_rmask == sp_m1) {
                                        gvn_set_alias(ctx, res, c1_op.u.val);
                                        return true;
                                    }
                                    if (sp_rmask == sp_m2) {
                                        gvn_set_alias(ctx, res, sp_c2v);
                                        return true;
                                    }
                                    PirOpcode sp_new_op;
                                    if (gvn_cc_to_cmp(sp_rmask, sp_cls, &sp_new_op)) {
                                        ins->op          = sp_new_op;
                                        ins->ty          = sp_ty;
                                        ins->flags       = PIR_FLAG_NONE;
                                        ins->operands[0] = sp_x;
                                        ins->operands[1] = sp_y;
                                        ctx->changed     = true;
                                        if (ctx->use_counts) {
                                            if (sv < ctx->nvals && ctx->use_counts[sv] > 0u) {
                                                ctx->use_counts[sv]--;
                                            }
                                            if (sp_x.kind == PIR_OPER_VAL && sp_x.u.val < ctx->nvals) {
                                                ctx->use_counts[sp_x.u.val]++;
                                            }
                                            if (sp_y.kind == PIR_OPER_VAL && sp_y.u.val < ctx->nvals) {
                                                ctx->use_counts[sp_y.u.val]++;
                                            }
                                        }
                                        return false;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Fold cmp_ne/cmp_eq with 0/1 boolean operands and single-bit tests. */
    if (ins->op == PIR_OP_CMP_NE || ins->op == PIR_OP_CMP_EQ) {
        uint64_t zc = 0u;
        PirOperand var_op;
        bool has_const = false;
        bool has_zero  = false;
        bool has_one   = false;
        if (get_int_const(ctx, ins->operands[1], cbits, &zc) &&
            ins->operands[0].kind == PIR_OPER_VAL) {
            var_op    = ins->operands[0];
            has_const = true;
            has_zero  = (zc == 0u);
            has_one   = (zc == 1u);
        } else if (get_int_const(ctx, ins->operands[0], cbits, &zc) &&
                   ins->operands[1].kind == PIR_OPER_VAL) {
            var_op    = ins->operands[1];
            has_const = true;
            has_zero  = (zc == 0u);
            has_one   = (zc == 1u);
        }
        if ((ins->op == PIR_OP_CMP_NE && has_zero) || (ins->op == PIR_OP_CMP_EQ && has_one)) {
            if (pir_type_eq(ins->ty, i8_ty) &&
                ((~gvn_known_zero_bits_op(ctx, var_op, 8u, 0)) & 0xFFu) <= 1u) {
                gvn_set_alias(ctx, res, var_op.u.val);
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
                            gvn_set_alias(ctx, res, inner);
                            return true;
                        }
                    }
                }
            }
        }
        /* Single-bit compare canonicalization:
         * cmp_eq(single_bit, 1<<k) -> cmp_ne(single_bit, 0)
         * cmp_ne(single_bit, 1<<k) -> cmp_eq(single_bit, 0)
         * (e.g. cmp_eq(and(x, 1), 1) -> cmp_ne(and(x, 1), 0), avoiding `li 1; bne`). */
        if (has_const && zc != 0u && (zc & (zc - 1u)) == 0u) {
            uint64_t cmask = pir_mask_bits(cbits);
            uint64_t poss = (~gvn_known_zero_bits_op(ctx, var_op, cbits, 0)) & cmask;
            if ((has_one && poss <= 1u) || poss == zc) {
                ins->op          = (ins->op == PIR_OP_CMP_EQ) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
                ins->operands[0] = var_op;
                ins->operands[1] = make_canon_imm(0u, cbits, ins->ty);
                has_zero = true;
                ctx->changed = true;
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
                            gvn_set_alias(ctx, res, bv);
                            return true;
                        }
                        if (gvn_rewrite_inverted_cmp(ins, dins)) {
                            return false;
                        }
                    }
                }
            }
        }
        /* Boolean-context CLZ/CTZ simplifications:
         *   ctz(x) == 0 / != 0 -> (x & 1) != 0 / == 0
         *   clz(x) == 0 / != 0 -> x <s 0 / x >=s 0
         *   clz(x) == 1 / != 1 -> x >s (SMAX >> 1) / x <=s (SMAX >> 1) */
        if (ctx->aggressive && cbits >= 2u && cbits <= 64u &&
            has_const && (has_zero || has_one) && var_op.u.val < ctx->nvals) {
            PirValueId btv = resolve_alias(ctx, var_op.u.val);
            PirInstId btdid = ctx->fn->values.data[btv].def_inst;
            if (btdid != PIR_INVALID_ID) {
                const PirInst *btd = &ctx->fn->insts.data[btdid];
                if ((btd->op == PIR_OP_CTZ || btd->op == PIR_OP_CLZ) &&
                    btd->operand_count == 1u && pir_type_eq(btd->ty, ins->ty)) {
                    PirOperand bx = btd->operands[0];
                    if (bx.kind == PIR_OPER_VAL && bx.u.val < ctx->nvals) {
                        bx.u.val = resolve_alias(ctx, bx.u.val);
                    }
                    bool is_eq = (ins->op == PIR_OP_CMP_EQ);
                    PirType ty = ins->ty;
                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                    if (btd->op == PIR_OP_CTZ && has_zero) {
                        PirValueId v_and = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty,
                                                               PIR_FLAG_NONE, bx,
                                                               pir_op_imm_i(1u, false, ty),
                                                               sline, sloc, "ctz0");
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = is_eq ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(v_and, ty);
                        ins->operands[1] = make_canon_imm(0u, cbits, ty);
                        ctx->changed     = true;
                        if (ctx->use_counts) {
                            if (btv < ctx->nvals && ctx->use_counts[btv] > 0u) ctx->use_counts[btv]--;
                            if (bx.kind == PIR_OPER_VAL && bx.u.val < ctx->nvals) ctx->use_counts[bx.u.val]++;
                        }
                        return false;
                    }
                    if (btd->op == PIR_OP_CLZ && has_zero) {
                        ins->op          = is_eq ? PIR_OP_CMP_LT_S : PIR_OP_CMP_GE_S;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = bx;
                        ins->operands[1] = make_canon_imm(0u, cbits, ty);
                        ctx->changed     = true;
                        if (ctx->use_counts) {
                            if (btv < ctx->nvals && ctx->use_counts[btv] > 0u) ctx->use_counts[btv]--;
                            if (bx.kind == PIR_OPER_VAL && bx.u.val < ctx->nvals) ctx->use_counts[bx.u.val]++;
                        }
                        return false;
                    }
                    if (btd->op == PIR_OP_CLZ && !has_zero && has_one) {
                        uint64_t half_smax = (uint64_t)gvn_smax(cbits) >> 1u;
                        PirOpcode new_op   = is_eq ? PIR_OP_CMP_GT_S : PIR_OP_CMP_LE_S;
                        PirOperand rhs_op  = fits_target_imm_for_op(ctx->target, new_op, half_smax, cbits)
                                             ? make_canon_imm(half_smax, cbits, ty)
                                             : pir_op_val(gvn_emit_const_before(ctx, blk_id, j_io, ty,
                                                                                half_smax, sline, sloc, "clz1"),
                                                          ty);
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = new_op;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = bx;
                        ins->operands[1] = rhs_op;
                        ctx->changed     = true;
                        if (ctx->use_counts) {
                            if (btv < ctx->nvals && ctx->use_counts[btv] > 0u) ctx->use_counts[btv]--;
                            if (bx.kind == PIR_OPER_VAL && bx.u.val < ctx->nvals) ctx->use_counts[bx.u.val]++;
                        }
                        return false;
                    }
                }
            }
        }
        /* High-mask zero-test -> sign or unsigned range check:
         *   (x & (-2^k)) == 0 -> x >=s 0 (if 2^k == SMIN) else x <u 2^k */
        if (ctx->aggressive && has_zero && cbits >= 2u && cbits <= 64u &&
            var_op.u.val < ctx->nvals) {
            PirValueId hmv = resolve_alias(ctx, var_op.u.val);
            PirInstId hmdid = ctx->fn->values.data[hmv].def_inst;
            if (hmdid != PIR_INVALID_ID) {
                const PirInst *hmd = &ctx->fn->insts.data[hmdid];
                if (hmd->op == PIR_OP_AND && hmd->operand_count == 2u &&
                    pir_type_eq(hmd->ty, ins->ty)) {
                    uint64_t hm_c = 0u;
                    PirOperand hm_x;
                    memset(&hm_x, 0, sizeof(hm_x));
                    bool ok_hm = false;
                    if (hmd->operands[0].kind == PIR_OPER_VAL &&
                        get_int_const(ctx, hmd->operands[1], cbits, &hm_c)) {
                        hm_x = hmd->operands[0];
                        ok_hm = true;
                    } else if (hmd->operands[1].kind == PIR_OPER_VAL &&
                               get_int_const(ctx, hmd->operands[0], cbits, &hm_c)) {
                        hm_x = hmd->operands[1];
                        ok_hm = true;
                    }
                    if (ok_hm) {
                        uint64_t hm_mask = pir_mask_bits(cbits);
                        uint64_t neg_m   = (UINT64_C(0) - (hm_c & hm_mask)) & hm_mask;
                        if (neg_m != 0u && (neg_m & (neg_m - 1u)) == 0u) {
                            if (hm_x.kind == PIR_OPER_VAL && hm_x.u.val < ctx->nvals) {
                                hm_x.u.val = resolve_alias(ctx, hm_x.u.val);
                            }
                            uint64_t smin_u = UINT64_C(1) << (cbits - 1u);
                            bool is_eq = (ins->op == PIR_OP_CMP_EQ);
                            PirType ty = ins->ty;
                            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                            if (neg_m == smin_u) {
                                ins->op          = is_eq ? PIR_OP_CMP_GE_S : PIR_OP_CMP_LT_S;
                                ins->flags       = PIR_FLAG_NONE;
                                ins->operands[0] = hm_x;
                                ins->operands[1] = make_canon_imm(0u, cbits, ty);
                            } else if (neg_m == 1u) {
                                ins->flags       = PIR_FLAG_NONE;
                                ins->operands[0] = hm_x;
                                ins->operands[1] = make_canon_imm(0u, cbits, ty);
                            } else {
                                PirOpcode new_op  = is_eq ? PIR_OP_CMP_LT_U : PIR_OP_CMP_GE_U;
                                PirOperand rhs_op = fits_target_imm_for_op(ctx->target, new_op, neg_m, cbits)
                                                    ? make_canon_imm(neg_m, cbits, ty)
                                                    : pir_op_val(gvn_emit_const_before(ctx, blk_id, j_io, ty,
                                                                                       neg_m, sline, sloc, "hmc"),
                                                                 ty);
                                ins = &ctx->fn->insts.data[iid];
                                ins->op          = new_op;
                                ins->flags       = PIR_FLAG_NONE;
                                ins->operands[0] = hm_x;
                                ins->operands[1] = rhs_op;
                            }
                            ctx->changed = true;
                            if (ctx->use_counts) {
                                if (hmv < ctx->nvals && ctx->use_counts[hmv] > 0u) ctx->use_counts[hmv]--;
                                if (hm_x.kind == PIR_OPER_VAL && hm_x.u.val < ctx->nvals) {
                                    ctx->use_counts[hm_x.u.val]++;
                                }
                            }
                            return false;
                        }
                    }
                }
            }
        }
        /* Granlund-Montgomery exact divisibility test (x % C == 0 / != 0). */
        if (gvn_try_fold_cmp_divisible(ctx, blk_id, j_io, iid, cbits)) {
            return false;
        }
    }
    return false;
}

/* select cond, t, f identities, select cond, 1, 0 -> cond / zext(cond), and
 * select.iN(c, trunc.iN(a), trunc.iN(b)) -> trunc.iN(select.iM(c, a, b)). */
static bool gvn_fold_select(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                            PirInstId iid, PirInst *ins, PirValueId res) {
    if (ins->operand_count != 3u) return false;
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
            gvn_set_alias(ctx, res, chosen.u.val);
            return true;
        }
        if (chosen.kind == PIR_OPER_IMM_INT) {
            uint32_t sbits = pir_scalar_int_bits(ins->ty);
            if (sbits == 0u) return false;
            uint64_t v = (chosen.u.imm_int.is_negative ? (0u - chosen.u.imm_int.lo) : chosen.u.imm_int.lo)
                         & pir_mask_bits(sbits);
            rewrite_to_const_int(ctx, ins, v, ins->ty);
            return true;
        }
    }
    /* Propagate dominated range constants and condition equalities into select arms. */
    uint32_t sbits = pir_scalar_int_bits(ins->ty);
    if (ctx->aggressive && sbits > 0u && sbits <= 64u) {
        /* 1. Dominated range-known constants on select arms (e.g. from enclosing br_cond). */
        for (uint32_t arm = 1u; arm <= 2u; ++arm) {
            if (ins->operands[arm].kind != PIR_OPER_VAL) continue;
            PirValueId av = resolve_alias(ctx, ins->operands[arm].u.val);
            if (av >= ctx->nvals) continue;
            PirInstId adid = ctx->fn->values.data[av].def_inst;
            if (adid != PIR_INVALID_ID && ctx->fn->insts.data[adid].op == PIR_OP_CONST) continue;
            if (ctx->ranges && ctx->ranges[av].valid &&
                ctx->ranges[av].bits == sbits && ctx->ranges[av].slo == ctx->ranges[av].shi) {
                int64_t sv = ctx->ranges[av].slo;
                if (sv >= -32768 && sv <= 65535) {
                    ins->operands[arm] = make_canon_imm((uint64_t)sv & pir_mask_bits(sbits),
                                                        sbits, ins->ty);
                    ctx->changed = true;
                }
            }
        }
        /* 2. Direct select-condition equality propagation:
         *    select(cmp_eq(v, C), v, y) -> select(cmp_eq(v, C), C, y)
         *    select(cmp_ne(v, C), y, v) -> select(cmp_ne(v, C), y, C)
         *    select(cmp_eq(a, b), a, b) -> b ; select(cmp_ne(a, b), b, a) -> b */
        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
            PirValueId c_id = resolve_alias(ctx, ins->operands[0].u.val);
            PirInstId c_did = ctx->fn->values.data[c_id].def_inst;
            if (c_did != PIR_INVALID_ID) {
                const PirInst *cd = &ctx->fn->insts.data[c_did];
                if ((cd->op == PIR_OP_CMP_EQ || cd->op == PIR_OP_CMP_NE) &&
                    cd->operand_count == 2u && pir_type_eq(cd->ty, ins->ty)) {
                    uint32_t eq_arm = (cd->op == PIR_OP_CMP_EQ) ? 1u : 2u;
                    uint32_t ne_arm = 3u - eq_arm;
                    if (ins->operands[eq_arm].kind == PIR_OPER_VAL) {
                        PirValueId ev = resolve_alias(ctx, ins->operands[eq_arm].u.val);
                        uint64_t kc = 0u;
                        bool matched_c = false;
                        if (cd->operands[0].kind == PIR_OPER_VAL &&
                            resolve_alias(ctx, cd->operands[0].u.val) == ev &&
                            get_int_const(ctx, cd->operands[1], sbits, &kc)) {
                            matched_c = true;
                        } else if (cd->operands[1].kind == PIR_OPER_VAL &&
                                   resolve_alias(ctx, cd->operands[1].u.val) == ev &&
                                   get_int_const(ctx, cd->operands[0], sbits, &kc)) {
                            matched_c = true;
                        }
                        if (matched_c) {
                            int64_t sk = pir_sext_bits(kc, sbits);
                            if (sk >= -32768 && sk <= 65535) {
                                ins->operands[eq_arm] = make_canon_imm(kc, sbits, ins->ty);
                                ctx->changed = true;
                            }
                        } else if (cd->operands[0].kind == PIR_OPER_VAL &&
                                   cd->operands[1].kind == PIR_OPER_VAL &&
                                   ins->operands[ne_arm].kind == PIR_OPER_VAL) {
                            PirValueId ca = resolve_alias(ctx, cd->operands[0].u.val);
                            PirValueId cb = resolve_alias(ctx, cd->operands[1].u.val);
                            PirValueId nv = resolve_alias(ctx, ins->operands[ne_arm].u.val);
                            if ((ev == ca && nv == cb) || (ev == cb && nv == ca)) {
                                gvn_set_alias(ctx, res, nv);
                                return true;
                            }
                        }
                    }
                }
            }
        }
        /* 3. Identical constant arms (e.g. after range/equality substitution above). */
        uint64_t k1_chk = 0u, k2_chk = 0u;
        if (get_int_const(ctx, ins->operands[1], sbits, &k1_chk) &&
            get_int_const(ctx, ins->operands[2], sbits, &k2_chk) &&
            k1_chk == k2_chk &&
            pir_operand_is_proven_bool_i8(ctx->fn, ins->operands[0])) {
            rewrite_to_const_int(ctx, ins, k1_chk, ins->ty);
            return true;
        }
    }
    /* select.iN cond, 1, 0 -> cond (same type) or zext.iN(cond) (wider int)
     * when cond is proven {0, 1}. */
    if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->operands[0].u.val < ctx->fn->values.len) {
        PirType cty = ctx->fn->values.data[ins->operands[0].u.val].type;
        uint32_t cbits = pir_scalar_int_bits(cty);
        uint64_t c1 = 0u, c2 = 0u;
        if (cbits > 0u &&
            get_int_const(ctx, ins->operands[1], sbits, &c1) && c1 == 1u &&
            get_int_const(ctx, ins->operands[2], sbits, &c2) && c2 == 0u &&
            ((~gvn_known_zero_bits_op(ctx, ins->operands[0], cbits, 0)) & pir_mask_bits(cbits)) <= 1u) {
            if (pir_type_eq(cty, ins->ty)) {
                gvn_set_alias(ctx, res, ins->operands[0].u.val);
                return true;
            }
            if (sbits > cbits) {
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
    /* Floored/Euclidean MOD by positive power of two:
     * select(r < 0, r + 2^k, r) or select(r >= 0, r, r + 2^k)
     * where r = rem_s(x, 2^k) -> x & (2^k - 1).
     * Exact for all two's-complement x (including INT_MIN) and all 2^k > 0. */
    if (sbits >= 8u && sbits <= 64u &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals &&
        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < ctx->nvals &&
        ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < ctx->nvals) {
        PirValueId cv_id = resolve_alias(ctx, ins->operands[0].u.val);
        PirValueId tv_id = resolve_alias(ctx, ins->operands[1].u.val);
        PirValueId fv_id = resolve_alias(ctx, ins->operands[2].u.val);
        PirInstId cid = ctx->fn->values.data[cv_id].def_inst;
        if (cid != PIR_INVALID_ID) {
            const PirInst *ci = &ctx->fn->insts.data[cid];
            uint64_t cz = 1u, cd = 0u, cr = 0u;
            PirValueId rem_v = PIR_INVALID_ID;
            PirValueId add_v = PIR_INVALID_ID;
            if (ci->operand_count == 2u && pir_type_eq(ci->ty, ins->ty) &&
                ci->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, ci->operands[1], sbits, &cz) && cz == 0u) {
                PirValueId c_lhs = resolve_alias(ctx, ci->operands[0].u.val);
                if (ci->op == PIR_OP_CMP_LT_S && c_lhs == fv_id) {
                    rem_v = fv_id;
                    add_v = tv_id;
                } else if (ci->op == PIR_OP_CMP_GE_S && c_lhs == tv_id) {
                    rem_v = tv_id;
                    add_v = fv_id;
                }
            }
            if (rem_v != PIR_INVALID_ID && add_v != PIR_INVALID_ID) {
                PirInstId rid = ctx->fn->values.data[rem_v].def_inst;
                PirInstId aid = ctx->fn->values.data[add_v].def_inst;
                if (rid != PIR_INVALID_ID && aid != PIR_INVALID_ID) {
                    const PirInst *ri = &ctx->fn->insts.data[rid];
                    const PirInst *ai = &ctx->fn->insts.data[aid];
                    if (ri->op == PIR_OP_REM_S && ri->operand_count == 2u &&
                        pir_type_eq(ri->ty, ins->ty) &&
                        get_int_const(ctx, ri->operands[1], sbits, &cr)) {
                        int64_t sd = pir_sext_bits(cr, sbits);
                        if (sd >= 2 && ((uint64_t)sd & ((uint64_t)sd - 1u)) == 0u &&
                            ai->op == PIR_OP_ADD && ai->operand_count == 2u &&
                            !has_trap_ovf_flag(ai->flags)) {
                            bool add_ok = false;
                            if (ai->operands[0].kind == PIR_OPER_VAL &&
                                resolve_alias(ctx, ai->operands[0].u.val) == rem_v &&
                                get_int_const(ctx, ai->operands[1], sbits, &cd) && cd == cr) {
                                add_ok = true;
                            } else if (ai->operands[1].kind == PIR_OPER_VAL &&
                                       resolve_alias(ctx, ai->operands[1].u.val) == rem_v &&
                                       get_int_const(ctx, ai->operands[0], sbits, &cd) && cd == cr) {
                                add_ok = true;
                            }
                            if (add_ok) {
                                PirOperand xop = ri->operands[0];
                                if (xop.kind == PIR_OPER_VAL && xop.u.val < ctx->nvals) {
                                    xop.u.val = resolve_alias(ctx, xop.u.val);
                                }
                                ins->op            = PIR_OP_AND;
                                ins->flags         = PIR_FLAG_NONE;
                                ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                                ins->operands[0]   = xop;
                                ins->operands[1]   = pir_op_imm_i((uint64_t)sd - 1u, false, ins->ty);
                                ins->operand_count = 2u;
                                ctx->changed       = true;
                                return false;
                            }
                        }
                    }
                }
            }
        }
    }
    /* select.iN(c, trunc.iN(a), trunc.iN(b)) -> trunc.iN(select.iM(c, a, b)) when
     * a and b share integer scalar type iM with N < M <= max_int_bits.
     * Replaces two truncations with one and lets demanded-bits strip zext(trunc) chains. */
    if (sbits > 0u && sbits < 32u &&
        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[2].kind == PIR_OPER_VAL &&
        ins->operands[1].u.val < ctx->nvals && ins->operands[2].u.val < ctx->nvals) {
        PirValueId v1 = resolve_alias(ctx, ins->operands[1].u.val);
        PirValueId v2 = resolve_alias(ctx, ins->operands[2].u.val);
        PirInstId d1 = ctx->fn->values.data[v1].def_inst;
        PirInstId d2 = ctx->fn->values.data[v2].def_inst;
        if (d1 != PIR_INVALID_ID && d2 != PIR_INVALID_ID) {
            const PirInst *i1 = &ctx->fn->insts.data[d1];
            const PirInst *i2 = &ctx->fn->insts.data[d2];
            if (i1->op == PIR_OP_TRUNC && i2->op == PIR_OP_TRUNC &&
                i1->operand_count == 1u && i2->operand_count == 1u &&
                pir_type_eq(i1->operands[0].type, i2->operands[0].type)) {
                PirType wty = i1->operands[0].type;
                uint32_t wbits = pir_scalar_int_bits(wty);
                uint32_t max_bits = (ctx->target && ctx->target->caps.max_int_bits > 0u)
                    ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
                if (wbits > sbits && wbits <= max_bits) {
                    PirOperand cop = ins->operands[0];
                    PirOperand aop = i1->operands[0];
                    PirOperand bop = i2->operands[0];
                    if (aop.kind == PIR_OPER_VAL && aop.u.val < ctx->nvals) {
                        aop.u.val = resolve_alias(ctx, aop.u.val);
                    }
                    if (bop.kind == PIR_OPER_VAL && bop.u.val < ctx->nvals) {
                        bop.u.val = resolve_alias(ctx, bop.u.val);
                    }
                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                    PirValueId ws = pir_fn_new_val(ctx->mod, ctx->fn, "selw", wty, blk_id, PIR_INVALID_ID, 0u);
                    gvn_grow_vals(ctx);
                    PirInst ni = pir_make_inst(PIR_OP_SELECT, wty, sline, sloc);
                    ni.operand_count = 3u;
                    ni.operands      = pir_alloc_ops(ctx->mod, 3u);
                    ni.operands[0]   = cop;
                    ni.operands[1]   = aop;
                    ni.operands[2]   = bop;
                    ni.results[0]    = ws;
                    gvn_insert_inst_before(ctx, blk_id, j_io, ni);
                    ins = &ctx->fn->insts.data[iid];
                    ins->op            = PIR_OP_TRUNC;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                    ins->operands[0]   = pir_op_val(ws, wty);
                    ins->operand_count = 1u;
                    ctx->changed       = true;
                    return false;
                }
            }
        }
    }
    /* Bit-select & bit-packing folding:
     *   select(cmp_ne(bit_b, 0), 1<<k, 0)                         -> bit_b / shl(bit_b, k-b) / shr(bit_b, b-k)
     *   select(cmp_eq(bit_b, 0), 0, 1<<k)                         -> bit_b / shl(bit_b, k-b) / shr(bit_b, b-k)
     *   select(cmp_ne(bit_b, 0), or(x, 1<<k), x)                  -> or(x, shifted_bit)
     *   select(cmp_eq(bit_b, 0), x, or(x, 1<<k))                  -> or(x, shifted_bit)
     *   select(cmp_ne(bit_b, 0), or(x, 1<<k), and(x, ~(1<<k)))    -> or(x, shifted_bit) when bit k of x is known 0
     *   select(b_bool, 1<<k, 0) (k > 0, !hw_cmov)                 -> shl(zext(b_bool), k)
     * where `bit_b` is any single-bit integer value (e.g. and(y, 1<<b)). */
    if (sbits >= 8u && sbits <= 64u &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
        PirValueId cond_v = resolve_alias(ctx, ins->operands[0].u.val);
        PirInstId cond_did = ctx->fn->values.data[cond_v].def_inst;
        PirOperand bit_op;
        memset(&bit_op, 0, sizeof(bit_op));
        bool have_bit = false;
        bool is_eq_zero = false;
        bool no_hw_cmov = !pir_target_has_hw_cmov(ctx->target);
        if (cond_did != PIR_INVALID_ID) {
            const PirInst *cd = &ctx->fn->insts.data[cond_did];
            if ((cd->op == PIR_OP_CMP_NE || cd->op == PIR_OP_CMP_EQ) &&
                cd->operand_count == 2u && cd->ty.kind == PIR_TYPE_SCALAR) {
                uint32_t cbits = pir_scalar_int_bits(cd->ty);
                uint64_t cz = 0u;
                if (cbits >= 8u && cbits <= 64u) {
                    PirOperand cand_op;
                    bool got_c = false;
                    if (cd->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, cd->operands[1], cbits, &cz)) {
                        cand_op = cd->operands[0];
                        got_c = true;
                    } else if (cd->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, cd->operands[0], cbits, &cz)) {
                        cand_op = cd->operands[1];
                        got_c = true;
                    }
                    if (got_c && (cz == 0u || cz == 1u)) {
                        cand_op.u.val = resolve_alias(ctx, cand_op.u.val);
                        cand_op.type  = cd->ty;
                        if (cz == 0u) {
                            bit_op     = cand_op;
                            is_eq_zero = (cd->op == PIR_OP_CMP_EQ);
                            have_bit   = true;
                        } else if (((~gvn_known_zero_bits_op(ctx, cand_op, cbits, 0)) & pir_mask_bits(cbits)) <= 1u) {
                            bit_op     = cand_op;
                            is_eq_zero = (cd->op == PIR_OP_CMP_NE);
                            have_bit   = true;
                        }
                    }
                }
            }
        }
        if (!have_bit) {
            PirType cv_ty = ctx->fn->values.data[cond_v].type;
            uint32_t cv_bits = pir_scalar_int_bits(cv_ty);
            if (cv_bits >= 8u && cv_bits <= 64u &&
                ((~gvn_known_zero_bits_op(ctx, pir_op_val(cond_v, cv_ty), cv_bits, 0)) &
                 pir_mask_bits(cv_bits)) <= 1u) {
                bool cond_is_cmp = (cond_did != PIR_INVALID_ID &&
                                    is_bool_producing_op(ctx->fn->insts.data[cond_did].op));
                if (!cond_is_cmp || no_hw_cmov) {
                    bit_op     = pir_op_val(cond_v, cv_ty);
                    is_eq_zero = false;
                    have_bit   = true;
                }
            }
        }
        if (have_bit && bit_op.kind == PIR_OPER_VAL && bit_op.u.val < ctx->nvals) {
            PirInstId bdid = ctx->fn->values.data[bit_op.u.val].def_inst;
            bool bit_is_cmp = (bdid != PIR_INVALID_ID && is_bool_producing_op(ctx->fn->insts.data[bdid].op));
            uint32_t bbits = pir_scalar_int_bits(bit_op.type);
            if ((!bit_is_cmp || (no_hw_cmov && !is_eq_zero)) && bbits >= 8u && bbits <= 64u) {
                uint64_t bposs = (~gvn_known_zero_bits_op(ctx, bit_op, bbits, 0)) & pir_mask_bits(bbits);
                bool single_bit = ((bposs & (bposs - 1u)) == 0u);
                if (single_bit) {
                    uint32_t bit_b = 0u;
                    if (bposs > 1u) {
                        while ((bposs >> bit_b) > 1u) bit_b++;
                    }
                    PirOperand set_arm  = is_eq_zero ? ins->operands[2] : ins->operands[1];
                    PirOperand base_arm = is_eq_zero ? ins->operands[1] : ins->operands[2];
                    uint64_t smask = pir_mask_bits(sbits);
                    uint64_t set_c = 0u, base_c = 0u;
                    bool matched_bs = false;
                    bool bs_has_x = false;
                    PirOperand x_op;
                    memset(&x_op, 0, sizeof(x_op));
                    uint32_t bit_k = 0u;
                    uint64_t bit_mask = 0u;

                    /* Case 1: select(cond, 1<<k, 0) */
                    if (get_int_const(ctx, set_arm, sbits, &set_c) &&
                        get_int_const(ctx, base_arm, sbits, &base_c) &&
                        base_c == 0u && set_c != 0u && (set_c & (set_c - 1u)) == 0u) {
                        bit_mask = set_c;
                        while ((set_c >> bit_k) > 1u) bit_k++;
                        matched_bs = true;
                        bs_has_x   = false;
                    }
                    /* Case 2: select(cond, or(x, 1<<k), x) or select(cond, or(x, 1<<k), and(x, ~(1<<k))) */
                    if (!matched_bs && !bit_is_cmp &&
                        set_arm.kind == PIR_OPER_VAL && set_arm.u.val < ctx->nvals) {
                        PirValueId sv = resolve_alias(ctx, set_arm.u.val);
                        PirInstId sdid = ctx->fn->values.data[sv].def_inst;
                        if (sdid != PIR_INVALID_ID) {
                            const PirInst *sd = &ctx->fn->insts.data[sdid];
                            if (sd->op == PIR_OP_OR && sd->operand_count == 2u && pir_type_eq(sd->ty, ins->ty)) {
                                uint64_t oc = 0u;
                                bool got_or = false;
                                if (sd->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, sd->operands[1], sbits, &oc)) {
                                    x_op = sd->operands[0];
                                    got_or = true;
                                } else if (sd->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, sd->operands[0], sbits, &oc)) {
                                    x_op = sd->operands[1];
                                    got_or = true;
                                }
                                if (got_or && oc != 0u && (oc & (oc - 1u)) == 0u) {
                                    x_op.u.val = resolve_alias(ctx, x_op.u.val);
                                    x_op.type  = ins->ty;
                                    bit_mask   = oc;
                                    while ((oc >> bit_k) > 1u) bit_k++;
                                    bool base_ok = false;
                                    if (base_arm.kind == PIR_OPER_VAL &&
                                        resolve_alias(ctx, base_arm.u.val) == x_op.u.val) {
                                        base_ok = true;
                                    } else if (base_arm.kind == PIR_OPER_VAL && base_arm.u.val < ctx->nvals) {
                                        PirValueId bv = resolve_alias(ctx, base_arm.u.val);
                                        PirInstId b_did = ctx->fn->values.data[bv].def_inst;
                                        if (b_did != PIR_INVALID_ID) {
                                            const PirInst *bd = &ctx->fn->insts.data[b_did];
                                            uint64_t ac = 0u;
                                            uint64_t want_clr = (~bit_mask) & smask;
                                            if (bd->op == PIR_OP_AND && bd->operand_count == 2u &&
                                                pir_type_eq(bd->ty, ins->ty) &&
                                                (((bd->operands[0].kind == PIR_OPER_VAL &&
                                                   resolve_alias(ctx, bd->operands[0].u.val) == x_op.u.val &&
                                                   get_int_const(ctx, bd->operands[1], sbits, &ac) && ac == want_clr) ||
                                                  (bd->operands[1].kind == PIR_OPER_VAL &&
                                                   resolve_alias(ctx, bd->operands[1].u.val) == x_op.u.val &&
                                                   get_int_const(ctx, bd->operands[0], sbits, &ac) && ac == want_clr))) &&
                                                (gvn_known_zero_bits_op(ctx, x_op, sbits, 0) & bit_mask) != 0u) {
                                                base_ok = true;
                                            }
                                        }
                                    }
                                    if (base_ok) {
                                        matched_bs = true;
                                        bs_has_x   = true;
                                    }
                                }
                            }
                        }
                    }
                    if (matched_bs && bit_k < sbits && bit_b < bbits) {
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        PirType rty = ins->ty;
                        /* Unwrap trunc(inner) if inner already has type rty and exact same single bit. */
                        if (bbits < sbits && bdid != PIR_INVALID_ID) {
                            const PirInst *bdef = &ctx->fn->insts.data[bdid];
                            if (bdef->op == PIR_OP_TRUNC && bdef->operand_count == 1u &&
                                bdef->operands[0].kind == PIR_OPER_VAL &&
                                pir_type_eq(bdef->operands[0].type, rty)) {
                                PirOperand inner_b = bdef->operands[0];
                                inner_b.u.val = resolve_alias(ctx, inner_b.u.val);
                                uint64_t inner_poss = (~gvn_known_zero_bits_op(ctx, inner_b, sbits, 0)) & smask;
                                if ((bposs <= 1u && inner_poss <= 1u) ||
                                    (bposs > 1u && inner_poss == bposs)) {
                                    bit_op = inner_b;
                                    bbits  = sbits;
                                }
                            }
                        }
                        /* Profitability gate:
                         * - cmp-produced boolean: only !bs_has_x with k > 0 and bbits <= sbits on !hw_cmov.
                         * - non-cmp single-bit (b > 0) with or(x, 1<<k): require <= 2 ops on hw_cmov targets. */
                        bool prof_ok = true;
                        if (bit_is_cmp) {
                            prof_ok = no_hw_cmov && !bs_has_x && bit_k > 0u &&
                                      bit_b == 0u && bbits <= sbits;
                        } else if (bit_b > 0u && bs_has_x && bbits != sbits &&
                                   bit_k != bit_b && !no_hw_cmov) {
                            prof_ok = false;
                        }
                        if (prof_ok) {
                            PirOperand cur_op = bit_op;
                            uint32_t cur_bits = bbits;
                            PirType cur_ty = bit_op.type;
                            if (cur_bits > sbits) {
                                if (bit_b > bit_k) {
                                    /* Must shift right in cur_bits BEFORE truncating so bit_b >= sbits is preserved. */
                                    uint32_t sh = bit_b - bit_k;
                                    PirValueId shv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR,
                                                                         cur_ty, cur_ty, PIR_FLAG_NONE, cur_op,
                                                                         pir_op_imm_i((uint64_t)sh, false, cur_ty),
                                                                         sline, sloc, "bsr");
                                    cur_op = pir_op_val(shv, cur_ty);
                                    bit_b  = bit_k;
                                }
                                if (!bs_has_x && bit_b == bit_k) {
                                    ins = &ctx->fn->insts.data[iid];
                                    ins->op            = PIR_OP_TRUNC;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                                    ins->operands[0]   = cur_op;
                                    ins->operand_count = 1u;
                                    ctx->changed       = true;
                                    return false;
                                }
                                PirValueId tv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_TRUNC, rty,
                                                                   cur_op, sline, sloc, "bst");
                                cur_op   = pir_op_val(tv, rty);
                                cur_bits = sbits;
                                cur_ty   = rty;
                            } else if (cur_bits < sbits) {
                                if (!bs_has_x && bit_b == bit_k) {
                                    ins = &ctx->fn->insts.data[iid];
                                    ins->op            = PIR_OP_ZEXT;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                                    ins->operands[0]   = cur_op;
                                    ins->operand_count = 1u;
                                    ctx->changed       = true;
                                    return false;
                                }
                                PirValueId zv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_ZEXT, rty,
                                                                   cur_op, sline, sloc, "bsz");
                                cur_op   = pir_op_val(zv, rty);
                                cur_bits = sbits;
                                cur_ty   = rty;
                            }
                            (void)cur_bits;
                            (void)cur_ty;
                            if (!bs_has_x) {
                                if (bit_k == bit_b) {
                                    gvn_set_alias(ctx, res, cur_op.u.val);
                                    return true;
                                }
                                PirOpcode shop = (bit_k > bit_b) ? PIR_OP_SHL : PIR_OP_SHR;
                                uint32_t sh = (bit_k > bit_b) ? (bit_k - bit_b) : (bit_b - bit_k);
                                ins = &ctx->fn->insts.data[iid];
                                ins->op            = shop;
                                ins->flags         = PIR_FLAG_NONE;
                                ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                                ins->operands[0]   = cur_op;
                                ins->operands[1]   = pir_op_imm_i((uint64_t)sh, false, rty);
                                ins->operand_count = 2u;
                                ctx->changed       = true;
                                return false;
                            }
                            PirOperand shifted_bit = cur_op;
                            if (bit_k != bit_b) {
                                PirOpcode shop = (bit_k > bit_b) ? PIR_OP_SHL : PIR_OP_SHR;
                                uint32_t sh = (bit_k > bit_b) ? (bit_k - bit_b) : (bit_b - bit_k);
                                PirValueId shv = gvn_emit_bin_before(ctx, blk_id, j_io, shop, rty, rty,
                                                                     PIR_FLAG_NONE, cur_op,
                                                                     pir_op_imm_i((uint64_t)sh, false, rty),
                                                                     sline, sloc,
                                                                     (shop == PIR_OP_SHL) ? "bsh" : "bsr");
                                shifted_bit = pir_op_val(shv, rty);
                            }
                            ins = &ctx->fn->insts.data[iid];
                            ins->op            = PIR_OP_OR;
                            ins->flags         = PIR_FLAG_NONE;
                            ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                            ins->operands[0]   = x_op;
                            ins->operands[1]   = shifted_bit;
                            ins->operand_count = 2u;
                            ctx->changed       = true;
                            return false;
                        }
                    }
                }
            }
        }
    }
    return false;
}

static uint32_t gvn_blk_loop_depth(const GvnCtx *ctx, PirBlockId b) {
    if (!ctx->blk_ldepth || b >= ctx->fn->blocks.len) return 0u;
    return ctx->blk_ldepth[b];
}

static uint32_t gvn_op_loop_depth(const GvnCtx *ctx, PirOperand op) {
    if (!ctx->blk_ldepth || op.kind != PIR_OPER_VAL || op.u.val >= ctx->fn->values.len) {
        return 0u;
    }
    PirBlockId db = ctx->fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID || db >= ctx->fn->blocks.len) return 0u;
    return ctx->blk_ldepth[db];
}

static bool gvn_is_scaled_index(GvnCtx *ctx, PirOperand op, uint32_t pbits) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals) return false;
    PirValueId v = resolve_alias(ctx, op.u.val);
    if (v >= ctx->fn->values.len) return false;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->operand_count != 2u || pir_scalar_int_bits(d->ty) != pbits) return false;
    uint64_t c = 0u;
    if (d->op == PIR_OP_SHL) {
        return d->operands[0].kind == PIR_OPER_VAL &&
               get_int_const(ctx, d->operands[1], pbits, &c) && c >= 1u && c <= 3u;
    }
    if (d->op == PIR_OP_MUL) {
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], pbits, &c)) {
            return c == 2u || c == 4u || c == 8u;
        }
        if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], pbits, &c)) {
            return c == 2u || c == 4u || c == 8u;
        }
    }
    return false;
}

/* ptr_add p, 0 -> p, reuse-gated stencil/LUT ptr_add(base, add/sub/shl(off, K)),
 * ptr_add(ptr_add(base, c1), c2) -> ptr_add(base, c1+c2), and canceling chains
 * ptr_add(ptr_add(ptr_add(b, c1), v), c2) -> ptr_add(ptr_add(b, c1+c2), v). */
static bool gvn_fold_ptr_add(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                             PirInstId iid, PirInst *ins, PirValueId res) {
    if (ins->operand_count != 2u || !ctx->target ||
        (ctx->target->ptr_bytes != 8u && ctx->target->ptr_bytes != 4u)) return false;
    uint32_t pbits = pir_scalar_int_bits(ins->ty);
    if (pbits == 0u) pbits = (uint32_t)ctx->target->ptr_bytes * 8u;
    int64_t min_off = -256;
    int64_t max_off = 32760;
    if (ctx->target->ptr_bytes == 4u) {
        if (!pir_target_ptr_add_imm_fits(ctx->target, -1)) {
            min_off = 0;
            max_off = 60;
        } else {
            min_off = -256;
            max_off = 2044;
        }
    }
    uint64_t off = 0u;
    if (ins->operands[0].kind == PIR_OPER_VAL &&
        !get_int_const(ctx, ins->operands[1], pbits, &off)) {
        /* Reuse-gated stencil/LUT offset folding:
         *   ptr_add(base, add/sub(off, K)) -> ptr_add(existing_ptr, K)
         *   ptr_add(base, shl(add/sub(i, C), s)) -> ptr_add(existing_ptr, C<<s)
         * when ptr_add(base, off) / ptr_add(base, shl(i, s)) is already in GVN. */
        if (ctx->aggressive && pbits == (uint32_t)ctx->target->ptr_bytes * 8u &&
            ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < ctx->nvals) {
            PirInstId oid = ctx->fn->values.data[ins->operands[1].u.val].def_inst;
            if (oid != PIR_INVALID_ID) {
                const PirInst *od = &ctx->fn->insts.data[oid];
                if ((od->op == PIR_OP_ADD || od->op == PIR_OP_SUB) && od->operand_count == 2u &&
                    pir_type_eq(od->ty, ins->ty) &&
                    (od->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    PirOperand var_off;
                    int64_t byte_k = 0;
                    bool ok_k = false;
                    uint64_t kc = 0u;
                    if (od->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, od->operands[1], pbits, &kc)) {
                        var_off = od->operands[0];
                        byte_k = pir_sext_bits(kc, pbits);
                        if (od->op == PIR_OP_SUB) {
                            if (byte_k == INT64_MIN) ok_k = false;
                            else { byte_k = -byte_k; ok_k = true; }
                        } else {
                            ok_k = true;
                        }
                    } else if (od->op == PIR_OP_ADD && od->operands[1].kind == PIR_OPER_VAL &&
                               get_int_const(ctx, od->operands[0], pbits, &kc)) {
                        var_off = od->operands[1];
                        byte_k = pir_sext_bits(kc, pbits);
                        ok_k = true;
                    }
                    if (ok_k && byte_k >= min_off && byte_k <= max_off) {
                        var_off.u.val = resolve_alias(ctx, var_off.u.val);
                        PirOperand base_op = ins->operands[0];
                        base_op.u.val = resolve_alias(ctx, base_op.u.val);
                        PirOperand pops[2] = { base_op, var_off };
                        PirInst probe = pir_make_inst(PIR_OP_PTR_ADD, ins->ty, 0u, 0u);
                        probe.operand_count = 2u;
                        PirValueId exist_p = gvn_lookup_expr(ctx, &probe, pops);
                        if (exist_p == PIR_INVALID_ID) {
                            probe.flags = PIR_FLAG_INBOUNDS;
                            exist_p = gvn_lookup_expr(ctx, &probe, pops);
                        }
                        if (exist_p != PIR_INVALID_ID) {
                            ins->flags       &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                            ins->operands[0]  = pir_op_val(exist_p, ins->operands[0].type);
                            ins->operands[1]  = pir_op_imm_i(byte_k < 0 ? (uint64_t)(-byte_k) : (uint64_t)byte_k,
                                                             byte_k < 0, ins->ty);
                            return false;
                        }
                    }
                } else if (od->op == PIR_OP_SHL && od->operand_count == 2u &&
                           pir_type_eq(od->ty, ins->ty) &&
                           (od->flags & PIR_FLAG_TRAP) == 0u &&
                           od->operands[0].kind == PIR_OPER_VAL && od->operands[0].u.val < ctx->nvals) {
                    uint64_t sc = 0u;
                    if (get_int_const(ctx, od->operands[1], pbits, &sc) && sc >= 1u && sc <= 3u) {
                        PirValueId sv0 = resolve_alias(ctx, od->operands[0].u.val);
                        PirInstId sid0 = (sv0 < ctx->nvals) ? ctx->fn->values.data[sv0].def_inst : PIR_INVALID_ID;
                        if (sid0 != PIR_INVALID_ID) {
                            const PirInst *sd0 = &ctx->fn->insts.data[sid0];
                            PirOperand base_idx;
                            memset(&base_idx, 0, sizeof(base_idx));
                            int64_t idx_delta = 0;
                            bool have_lut = false;
                            if ((sd0->op == PIR_OP_ADD || sd0->op == PIR_OP_SUB) &&
                                sd0->operand_count == 2u && pir_type_eq(sd0->ty, ins->ty) &&
                                (sd0->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                                uint64_t kc = 0u;
                                if (sd0->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, sd0->operands[1], pbits, &kc)) {
                                    base_idx = sd0->operands[0];
                                    idx_delta = pir_sext_bits(kc, pbits);
                                    if (sd0->op == PIR_OP_SUB) {
                                        if (idx_delta != INT64_MIN) { idx_delta = -idx_delta; have_lut = true; }
                                    } else {
                                        have_lut = true;
                                    }
                                } else if (sd0->op == PIR_OP_ADD && sd0->operands[1].kind == PIR_OPER_VAL &&
                                           get_int_const(ctx, sd0->operands[0], pbits, &kc)) {
                                    base_idx = sd0->operands[1];
                                    idx_delta = pir_sext_bits(kc, pbits);
                                    have_lut = true;
                                }
                                if (have_lut) base_idx.u.val = resolve_alias(ctx, base_idx.u.val);
                            } else if (pbits == 64u &&
                                       (sd0->op == PIR_OP_SEXT || sd0->op == PIR_OP_ZEXT) &&
                                       sd0->operand_count == 1u &&
                                       sd0->operands[0].kind == PIR_OPER_VAL &&
                                       pir_scalar_int_bits(sd0->operands[0].type) == 32u) {
                                PirValueId av = resolve_alias(ctx, sd0->operands[0].u.val);
                                PirInstId aid = (av < ctx->nvals) ? ctx->fn->values.data[av].def_inst : PIR_INVALID_ID;
                                if (aid != PIR_INVALID_ID) {
                                    const PirInst *ad = &ctx->fn->insts.data[aid];
                                    if ((ad->op == PIR_OP_ADD || ad->op == PIR_OP_SUB) &&
                                        ad->operand_count == 2u && pir_scalar_int_bits(ad->ty) == 32u &&
                                        (ad->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                                        PirOperand x_op;
                                        uint64_t kc = 0u;
                                        bool ok_k = false;
                                        if (ad->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ad->operands[1], 32u, &kc)) {
                                            x_op = ad->operands[0];
                                            idx_delta = pir_sext_bits(kc, 32u);
                                            if (ad->op == PIR_OP_SUB) idx_delta = -idx_delta;
                                            ok_k = true;
                                        } else if (ad->op == PIR_OP_ADD && ad->operands[1].kind == PIR_OPER_VAL &&
                                                   get_int_const(ctx, ad->operands[0], 32u, &kc)) {
                                            x_op = ad->operands[1];
                                            idx_delta = pir_sext_bits(kc, 32u);
                                            ok_k = true;
                                        }
                                        if (ok_k && idx_delta != 0 && idx_delta > -2147483648LL && idx_delta < 2147483648LL) {
                                            int64_t xlo = 0, xhi = 0;
                                            bool got_sr = gvn_get_srange(ctx, x_op, 32u, &xlo, &xhi);
                                            uint64_t x_kz = gvn_known_zero_bits_op(ctx, x_op, 32u, 0);
                                            uint64_t x_max_u = (~x_kz) & UINT64_C(0xFFFFFFFF);
                                            bool x_nonneg = (got_sr && xlo >= 0) || (((x_kz >> 31u) & 1u) != 0u);
                                            bool no_wrap = false;
                                            if (sd0->op == PIR_OP_SEXT) {
                                                no_wrap = ((ad->flags & PIR_FLAG_UNSAFE_S) != 0u) ||
                                                          (got_sr && xlo + idx_delta >= -2147483648LL &&
                                                           xhi + idx_delta <= 2147483647LL);
                                            } else {
                                                bool d_nuw = ((ad->flags & PIR_FLAG_UNSAFE_U) != 0u) &&
                                                             ((idx_delta > 0 && ad->op == PIR_OP_ADD) ||
                                                              (idx_delta < 0 && ad->op == PIR_OP_SUB));
                                                bool has_ur = got_sr && xlo >= 0 && xlo + idx_delta >= 0 &&
                                                              xhi + idx_delta <= INT64_C(0xFFFFFFFF);
                                                bool has_kz = (idx_delta > 0) &&
                                                              (x_max_u + (uint64_t)idx_delta <= UINT64_C(0xFFFFFFFF));
                                                no_wrap = d_nuw || has_ur || has_kz;
                                            }
                                            if (no_wrap) {
                                                x_op.u.val = resolve_alias(ctx, x_op.u.val);
                                                PirOperand eop[1] = { x_op };
                                                PirInst eprobe = pir_make_inst(sd0->op, ins->ty, 0u, 0u);
                                                eprobe.operand_count = 1u;
                                                PirValueId ext_v = gvn_lookup_expr(ctx, &eprobe, eop);
                                                if (ext_v == PIR_INVALID_ID && x_nonneg) {
                                                    eprobe.op = (sd0->op == PIR_OP_SEXT) ? PIR_OP_ZEXT : PIR_OP_SEXT;
                                                    ext_v = gvn_lookup_expr(ctx, &eprobe, eop);
                                                }
                                                if (ext_v != PIR_INVALID_ID) {
                                                    base_idx = pir_op_val(ext_v, ins->ty);
                                                    have_lut = true;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            if (have_lut && idx_delta != 0 && idx_delta >= -4096 && idx_delta <= 4096) {
                                int64_t byte_k = idx_delta * (INT64_C(1) << sc);
                                if (byte_k >= min_off && byte_k <= max_off) {
                                    PirOperand shops[2] = { base_idx, pir_op_imm_i(sc, false, ins->ty) };
                                    PirInst shprobe = pir_make_inst(PIR_OP_SHL, ins->ty, 0u, 0u);
                                    shprobe.operand_count = 2u;
                                    PirValueId sh_v = gvn_lookup_expr(ctx, &shprobe, shops);
                                    if (sh_v != PIR_INVALID_ID) {
                                        PirOperand base_op = ins->operands[0];
                                        base_op.u.val = resolve_alias(ctx, base_op.u.val);
                                        PirOperand pops[2] = { base_op, pir_op_val(sh_v, ins->ty) };
                                        PirInst pprobe = pir_make_inst(PIR_OP_PTR_ADD, ins->ty, 0u, 0u);
                                        pprobe.operand_count = 2u;
                                        PirValueId exist_p = gvn_lookup_expr(ctx, &pprobe, pops);
                                        if (exist_p == PIR_INVALID_ID) {
                                            pprobe.flags = PIR_FLAG_INBOUNDS;
                                            exist_p = gvn_lookup_expr(ctx, &pprobe, pops);
                                        }
                                        if (exist_p != PIR_INVALID_ID) {
                                            ins->flags       &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                                            ins->operands[0]  = pir_op_val(exist_p, ins->operands[0].type);
                                            ins->operands[1]  = pir_op_imm_i(byte_k < 0 ? (uint64_t)(-byte_k) : (uint64_t)byte_k,
                                                                             byte_k < 0, ins->ty);
                                            return false;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return false;
    }
    if (ins->operands[0].kind != PIR_OPER_VAL) return false;
    if (off == 0u && (ins->flags & PIR_FLAG_INBOUNDS) == 0u) {
        gvn_set_alias(ctx, res, ins->operands[0].u.val);
        return true;
    }
    if (ctx->target->ptr_bytes != 8u && ctx->target->ptr_bytes != 4u) return false;
    PirValueId bv = ins->operands[0].u.val;
    if (bv >= ctx->nvals) return false;
    PirInstId did = ctx->fn->values.data[bv].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    uint64_t c1 = 0u;
    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
        d->operands[0].kind == PIR_OPER_VAL &&
        pir_type_eq(d->ty, ins->ty) &&
        get_int_const(ctx, d->operands[1], pbits, &c1)) {
        int64_t s1  = pir_sext_bits(c1, pbits);
        int64_t s2  = pir_sext_bits(off, pbits);
        int64_t sum = (int64_t)((uint64_t)s1 + (uint64_t)s2);
        bool same_sign = ((s1 >= 0 && s2 >= 0) || (s1 <= 0 && s2 <= 0));
        bool keep_ib = ((ins->flags & PIR_FLAG_INBOUNDS) != 0u &&
                        (d->flags & PIR_FLAG_INBOUNDS) != 0u && same_sign);
        if (sum == 0 && !keep_ib && (ins->flags & PIR_FLAG_INBOUNDS) == 0u &&
            (d->flags & PIR_FLAG_INBOUNDS) == 0u) {
            gvn_set_alias(ctx, res, d->operands[0].u.val);
            return true;
        }
        if (ctx->target->ptr_bytes == 4u) {
            if (s1 < -1000000 || s1 > 1000000 || s2 < -1000000 || s2 > 1000000) return false;
        }
        if (sum >= min_off && sum <= max_off) {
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
    /* Reassociate canceling/collapsible constant ptr_add chains:
     *   ptr_add(ptr_add(ptr_add(b, c1), v), c2) -> ptr_add(b, v)                when c1 + c2 == 0
     *                                           -> ptr_add(ptr_add(b, c1+c2), v) when c1+c2 fits & reused/1-use */
    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
        d->operands[0].kind == PIR_OPER_VAL && d->operands[1].kind == PIR_OPER_VAL &&
        pir_type_eq(d->ty, ins->ty)) {
        PirValueId p1v = resolve_alias(ctx, d->operands[0].u.val);
        if (p1v < ctx->nvals && ctx->fn->values.data[p1v].def_inst != PIR_INVALID_ID) {
            const PirInst *d1 = &ctx->fn->insts.data[ctx->fn->values.data[p1v].def_inst];
            if (d1->op == PIR_OP_PTR_ADD && d1->operand_count == 2u &&
                d1->operands[0].kind == PIR_OPER_VAL &&
                pir_type_eq(d1->ty, ins->ty) &&
                get_int_const(ctx, d1->operands[1], pbits, &c1)) {
                int64_t s1 = pir_sext_bits(c1, pbits);
                int64_t s2 = pir_sext_bits(off, pbits);
                int64_t sum = 0;
                if (gvn_safe_add_i64(s1, s2, &sum) &&
                    (pbits == 64u || (sum >= INT32_MIN && sum <= INT32_MAX))) {
                    PirOperand b_op = d1->operands[0];
                    PirOperand v_op = d->operands[1];
                    b_op.u.val = resolve_alias(ctx, b_op.u.val);
                    v_op.u.val = resolve_alias(ctx, v_op.u.val);
                    if (sum == 0) {
                        ins->flags       &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                        ins->operands[0]  = b_op;
                        ins->operands[1]  = v_op;
                        ctx->changed      = true;
                        return false;
                    }
                    if (ctx->aggressive && sum >= min_off && sum <= max_off) {
                        PirOperand c_imm = pir_op_imm_i(sum < 0 ? (uint64_t)(-sum) : (uint64_t)sum,
                                                        sum < 0, ins->ty);
                        PirOperand bops[2] = { b_op, c_imm };
                        PirInst bprobe = pir_make_inst(PIR_OP_PTR_ADD, ins->ty, 0u, 0u);
                        bprobe.operand_count = 2u;
                        PirValueId exist_b = gvn_lookup_expr(ctx, &bprobe, bops);
                        if (exist_b == PIR_INVALID_ID) {
                            bprobe.flags = PIR_FLAG_INBOUNDS;
                            exist_b = gvn_lookup_expr(ctx, &bprobe, bops);
                        }
                        if (exist_b == PIR_INVALID_ID && ctx->use_counts &&
                            bv < ctx->nvals && ctx->use_counts[bv] == 1u) {
                            PirType ptr_ty = ctx->fn->values.data[res].type;
                            PirType idx_ty = ins->ty;
                            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                            exist_b = pir_fn_new_val(ctx->mod, ctx->fn, "pa_c", ptr_ty, blk_id, PIR_INVALID_ID, 0u);
                            gvn_grow_vals(ctx);
                            PirInst ni = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                            ni.flags         = PIR_FLAG_NONE;
                            ni.operand_count = 2u;
                            ni.operands      = pir_alloc_ops(ctx->mod, 2u);
                            ni.operands[0]   = b_op;
                            ni.operands[1]   = c_imm;
                            ni.results[0]    = exist_b;
                            gvn_insert_inst_before(ctx, blk_id, j_io, ni);
                            gvn_insert_entry(ctx, &ni, bops, exist_b);
                            ins = &ctx->fn->insts.data[iid];
                        }
                        if (exist_b != PIR_INVALID_ID) {
                            ins->flags       &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                            ins->operands[0]  = pir_op_val(exist_b, ins->operands[0].type);
                            ins->operands[1]  = v_op;
                            ctx->changed      = true;
                            return false;
                        }
                    }
                }
            }
        }
        /* 64-bit 2-level reassociation:
         *   ptr_add(ptr_add(base, var_off), C) -> ptr_add(ptr_add(base, C), var_off)
         * when base is strictly more loop-invariant than var_off (so LICM hoists ptr_add(base, C)
         * to the preheader, turning 1-based F77/Ada `add + ldur` into 1-insn `[base', idx, lsl #s]`),
         * or when var_off is a scaled index and ptr_add(base, C) is already available / 1-use negative. */
        if (ctx->reassoc_ptr64 && ctx->aggressive && ctx->target->ptr_bytes == 8u) {
            int64_t r_s2 = pir_sext_bits(off, pbits);
            if (r_s2 < 0 && r_s2 >= -4095) {
                PirOperand r_bop = d->operands[0];
                PirOperand r_vop = d->operands[1];
                r_bop.u.val = resolve_alias(ctx, r_bop.u.val);
                r_vop.u.val = resolve_alias(ctx, r_vop.u.val);
                uint64_t r_vdummy = 0u;
                if (!get_int_const(ctx, r_vop, pbits, &r_vdummy)) {
                    uint32_t d_base = gvn_op_loop_depth(ctx, r_bop);
                    uint32_t d_var  = gvn_op_loop_depth(ctx, r_vop);
                    uint32_t d_cur  = gvn_blk_loop_depth(ctx, blk_id);
                    bool more_inv   = (d_base < d_var) && (d_base < d_cur);
                    bool is_scaled  = gvn_is_scaled_index(ctx, r_vop, pbits);
                    if (more_inv || is_scaled) {
                        PirOperand r_cimm = pir_op_imm_i(
                            r_s2 < 0 ? (uint64_t)(-r_s2) : (uint64_t)r_s2,
                            r_s2 < 0, ins->ty);
                        PirOperand r_bops[2] = { r_bop, r_cimm };
                        PirInst r_bprobe = pir_make_inst(PIR_OP_PTR_ADD, ins->ty, 0u, 0u);
                        r_bprobe.operand_count = 2u;
                        PirValueId r_exist = gvn_lookup_expr(ctx, &r_bprobe, r_bops);
                        if (r_exist == PIR_INVALID_ID) {
                            r_bprobe.flags = PIR_FLAG_INBOUNDS;
                            r_exist = gvn_lookup_expr(ctx, &r_bprobe, r_bops);
                        }
                        if (r_exist == PIR_INVALID_ID) {
                            bool bv_one_use = (ctx->use_counts && bv < ctx->nvals &&
                                               ctx->use_counts[bv] == 1u);
                            bool allow_emit = (bv_one_use && (more_inv || is_scaled)) ||
                                              (more_inv && r_s2 < -256);
                            if (allow_emit) {
                                PirType ptr_ty = ctx->fn->values.data[res].type;
                                PirType idx_ty = ins->ty;
                                uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                                r_exist = pir_fn_new_val(ctx->mod, ctx->fn, "pa_c", ptr_ty,
                                                         blk_id, PIR_INVALID_ID, 0u);
                                gvn_grow_vals(ctx);
                                PirInst ni = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                                ni.flags         = PIR_FLAG_NONE;
                                ni.operand_count = 2u;
                                ni.operands      = pir_alloc_ops(ctx->mod, 2u);
                                ni.operands[0]   = r_bop;
                                ni.operands[1]   = r_cimm;
                                ni.results[0]    = r_exist;
                                gvn_insert_inst_before(ctx, blk_id, j_io, ni);
                                gvn_insert_entry(ctx, &ni, r_bops, r_exist);
                                ins = &ctx->fn->insts.data[iid];
                            }
                        }
                        if (r_exist != PIR_INVALID_ID) {
                            ins->flags       &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                            ins->operands[0]  = pir_op_val(r_exist, ins->operands[0].type);
                            ins->operands[1]  = r_vop;
                            ctx->changed      = true;
                            return false;
                        }
                    }
                }
            }
        }
    }
    return false;
}

/* Constant float casts, IEEE-754 scalar FP arithmetic/compare folding, and exact fdiv(x, +/-2^k) -> fmul. */
static bool gvn_fold_float(GvnCtx *ctx, PirInst *ins) {
    if (ins->ty.kind != PIR_TYPE_SCALAR ||
        (ins->ty.u.scalar != PIR_SCALAR_F32 && ins->ty.u.scalar != PIR_SCALAR_F64)) {
        return false;
    }
    if (ins->op == PIR_OP_FNEG && ins->operand_count == 1u) {
        PirScalarType sk = ins->ty.u.scalar;
        uint64_t fb = 0u;
        if (get_float_const(ctx, ins->operands[0], sk, &fb)) {
            uint64_t out_fb = (sk == PIR_SCALAR_F32)
                              ? (uint64_t)((uint32_t)fb ^ (1u << 31u))
                              : (fb ^ (UINT64_C(1) << 63u));
            rewrite_to_const_float(ctx, ins, out_fb, ins->ty);
            return true;
        }
        return false;
    }
    if ((ins->op == PIR_OP_SITOFP || ins->op == PIR_OP_UITOFP) && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        uint64_t a = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &a)) {
            if (ins->ty.u.scalar == PIR_SCALAR_F64) {
                double d = (ins->op == PIR_OP_SITOFP) ? (double)pir_sext_bits(a, sbits) : (double)a;
                uint64_t fb = 0u;
                memcpy(&fb, &d, sizeof(fb));
                rewrite_to_const_float(ctx, ins, fb, ins->ty);
                return true;
            }
            float f = (ins->op == PIR_OP_SITOFP) ? (float)pir_sext_bits(a, sbits) : (float)a;
            uint32_t fb32 = 0u;
            memcpy(&fb32, &f, sizeof(fb32));
            rewrite_to_const_float(ctx, ins, (uint64_t)fb32, ins->ty);
            return true;
        }
        return false;
    }
    if ((ins->op == PIR_OP_FPEXT || ins->op == PIR_OP_FPTRUNC) && ins->operand_count == 1u &&
        ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (ins->operands[0].type.u.scalar == PIR_SCALAR_F32 ||
         ins->operands[0].type.u.scalar == PIR_SCALAR_F64)) {
        PirScalarType ssk = ins->operands[0].type.u.scalar;
        /* fptrunc.f32(fpext.f64(x: f32)) -> x (exact IEEE-754 identity on f32 values;
         * eliminates redundant f32->f64->f32 casts and soft-f64 libcalls after inlining). */
        if (ins->op == PIR_OP_FPTRUNC && ssk == PIR_SCALAR_F64 &&
            ins->ty.u.scalar == PIR_SCALAR_F32 &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
            PirValueId sv = resolve_alias(ctx, ins->operands[0].u.val);
            PirInstId did = ctx->fn->values.data[sv].def_inst;
            if (did != PIR_INVALID_ID) {
                const PirInst *d = &ctx->fn->insts.data[did];
                if (d->op == PIR_OP_FPEXT && d->operand_count == 1u &&
                    d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < ctx->nvals &&
                    pir_type_eq(ctx->fn->values.data[d->operands[0].u.val].type, ins->ty)) {
                    PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
                    gvn_set_alias(ctx, ins->results[0], xv);
                    return true;
                }
            }
        }
        uint64_t fb = 0u;
        if (get_float_const(ctx, ins->operands[0], ssk, &fb)) {
            if (ins->op == PIR_OP_FPEXT && ssk == PIR_SCALAR_F32 && ins->ty.u.scalar == PIR_SCALAR_F64) {
                uint32_t b32 = (uint32_t)(fb & 0xFFFFFFFFu);
                float f = 0.0f;
                memcpy(&f, &b32, sizeof(f));
                if (isnan(f)) return false;
                double d = (double)f;
                uint64_t out_fb = 0u;
                memcpy(&out_fb, &d, sizeof(out_fb));
                rewrite_to_const_float(ctx, ins, out_fb, ins->ty);
                return true;
            }
            if (ins->op == PIR_OP_FPTRUNC && ssk == PIR_SCALAR_F64 && ins->ty.u.scalar == PIR_SCALAR_F32) {
                double d = 0.0;
                memcpy(&d, &fb, sizeof(d));
                if (isnan(d)) return false;
                float f = (float)d;
                uint32_t out_fb = 0u;
                memcpy(&out_fb, &f, sizeof(out_fb));
                rewrite_to_const_float(ctx, ins, (uint64_t)out_fb, ins->ty);
                return true;
            }
        }
        return false;
    }
    if (ins->op == PIR_OP_BITCAST && ins->operand_count == 1u &&
        ins->operands[0].type.kind == PIR_TYPE_SCALAR) {
        uint32_t dbits = (ins->ty.u.scalar == PIR_SCALAR_F32) ? 32u : 64u;
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits == dbits) {
            uint64_t a = 0u;
            if (get_int_const(ctx, ins->operands[0], sbits, &a)) {
                rewrite_to_const_float(ctx, ins, a, ins->ty);
                return true;
            }
        } else if (ins->operands[0].type.u.scalar == ins->ty.u.scalar) {
            uint64_t fb = 0u;
            if (get_float_const(ctx, ins->operands[0], ins->ty.u.scalar, &fb)) {
                rewrite_to_const_float(ctx, ins, fb, ins->ty);
                return true;
            }
        }
        return false;
    }
    if (ins->op >= PIR_OP_FCMP_OEQ && ins->op <= PIR_OP_FCMP_UGE && ins->operand_count == 2u) {
        PirScalarType sk = ins->ty.u.scalar;
        uint64_t fa = 0u, fb = 0u;
        if (get_float_const(ctx, ins->operands[0], sk, &fa) &&
            get_float_const(ctx, ins->operands[1], sk, &fb)) {
            double a = 0.0, b = 0.0;
            if (sk == PIR_SCALAR_F32) {
                uint32_t a32 = (uint32_t)(fa & UINT64_C(0xFFFFFFFF));
                uint32_t b32 = (uint32_t)(fb & UINT64_C(0xFFFFFFFF));
                float af = 0.0f, bf = 0.0f;
                memcpy(&af, &a32, sizeof(af));
                memcpy(&bf, &b32, sizeof(bf));
                a = (double)af;
                b = (double)bf;
            } else {
                memcpy(&a, &fa, sizeof(a));
                memcpy(&b, &fb, sizeof(b));
            }
            bool unord = isnan(a) || isnan(b);
            bool cres = false;
            if (unord) {
                cres = (ins->op >= PIR_OP_FCMP_UEQ && ins->op <= PIR_OP_FCMP_UGE);
            } else if (ins->op == PIR_OP_FCMP_OEQ || ins->op == PIR_OP_FCMP_UEQ) {
                cres = (a == b);
            } else if (ins->op == PIR_OP_FCMP_ONE || ins->op == PIR_OP_FCMP_UNE) {
                cres = (a != b);
            } else if (ins->op == PIR_OP_FCMP_OLT || ins->op == PIR_OP_FCMP_ULT) {
                cres = (a < b);
            } else if (ins->op == PIR_OP_FCMP_OLE || ins->op == PIR_OP_FCMP_ULE) {
                cres = (a <= b);
            } else if (ins->op == PIR_OP_FCMP_OGT || ins->op == PIR_OP_FCMP_UGT) {
                cres = (a > b);
            } else if (ins->op == PIR_OP_FCMP_OGE || ins->op == PIR_OP_FCMP_UGE) {
                cres = (a >= b);
            }
            rewrite_to_const_int(ctx, ins, cres ? 1u : 0u, pir_type_scalar(PIR_SCALAR_I8));
            return true;
        }
        return false;
    }
    if ((ins->op == PIR_OP_FADD || ins->op == PIR_OP_FSUB ||
         ins->op == PIR_OP_FMUL || ins->op == PIR_OP_FDIV) &&
        ins->operand_count == 2u) {
        PirScalarType sk = ins->ty.u.scalar;
        uint64_t fa = 0u, fb = 0u;
        if (get_float_const(ctx, ins->operands[0], sk, &fa) &&
            get_float_const(ctx, ins->operands[1], sk, &fb)) {
            if (sk == PIR_SCALAR_F32) {
                uint32_t a32 = (uint32_t)(fa & UINT64_C(0xFFFFFFFF));
                uint32_t b32 = (uint32_t)(fb & UINT64_C(0xFFFFFFFF));
                float a = 0.0f, b = 0.0f, r = 0.0f;
                memcpy(&a, &a32, sizeof(a));
                memcpy(&b, &b32, sizeof(b));
                if (isnan(a) || isnan(b)) return false;
                if (ins->op == PIR_OP_FDIV && b == 0.0f) return false;
                if (ins->op == PIR_OP_FADD) r = a + b;
                else if (ins->op == PIR_OP_FSUB) r = a - b;
                else if (ins->op == PIR_OP_FMUL) r = a * b;
                else r = a / b;
                if (isnan(r)) return false;
                uint32_t r32 = 0u;
                memcpy(&r32, &r, sizeof(r32));
                rewrite_to_const_float(ctx, ins, (uint64_t)r32, ins->ty);
                return true;
            }
            double a = 0.0, b = 0.0, r = 0.0;
            memcpy(&a, &fa, sizeof(a));
            memcpy(&b, &fb, sizeof(b));
            if (isnan(a) || isnan(b)) return false;
            if (ins->op == PIR_OP_FDIV && b == 0.0) return false;
            if (ins->op == PIR_OP_FADD) r = a + b;
            else if (ins->op == PIR_OP_FSUB) r = a - b;
            else if (ins->op == PIR_OP_FMUL) r = a * b;
            else r = a / b;
            if (isnan(r)) return false;
            uint64_t r64 = 0u;
            memcpy(&r64, &r, sizeof(r64));
            rewrite_to_const_float(ctx, ins, r64, ins->ty);
            return true;
        }
        if (ins->op != PIR_OP_FDIV) {
            return false;
        }
    }
    if (ins->op == PIR_OP_FDIV && ins->operand_count == 2u) {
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
                    ctx->changed     = true;
                    return false;
                }
                if ((ins->flags & PIR_FLAG_FAST) != 0u && exp >= 2u && exp <= 2044u) {
                    uint64_t lhs_fb = 0u;
                    if (!get_float_const(ctx, ins->operands[0], PIR_SCALAR_F64, &lhs_fb)) {
                        double d = 0.0;
                        memcpy(&d, &fb, sizeof(d));
                        double r = 1.0 / d;
                        uint64_t rbits = 0u;
                        memcpy(&rbits, &r, sizeof(rbits));
                        uint64_t rexp = (rbits >> 52u) & 0x7FFu;
                        if (rexp >= 2u && rexp <= 2044u) {
                            ins->op          = PIR_OP_FMUL;
                            ins->operands[1] = make_float_imm(rbits, ins->ty);
                            ctx->changed     = true;
                            return false;
                        }
                    }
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
                    ctx->changed     = true;
                    return false;
                }
                if ((ins->flags & PIR_FLAG_FAST) != 0u && exp >= 2u && exp <= 252u) {
                    uint64_t lhs_fb = 0u;
                    if (!get_float_const(ctx, ins->operands[0], PIR_SCALAR_F32, &lhs_fb)) {
                        float f = 0.0f;
                        memcpy(&f, &fb32, sizeof(f));
                        float r = 1.0f / f;
                        uint32_t rbits = 0u;
                        memcpy(&rbits, &r, sizeof(rbits));
                        uint32_t rexp = (rbits >> 23u) & 0xFFu;
                        if (rexp >= 2u && rexp <= 252u) {
                            ins->op          = PIR_OP_FMUL;
                            ins->operands[1] = make_float_imm((uint64_t)rbits, ins->ty);
                            ctx->changed     = true;
                            return false;
                        }
                    }
                }
            }
        }
    }
    return false;
}

/* Range-check fold:
 *   is_or == false: (x >= lo) & (x <= hi) -> (unsigned)(x - lo) <= (hi - lo)
 *   is_or == true:  (x < lo)  | (x > hi)  -> (unsigned)(x - lo) >  (hi - lo)
 * Returns true if `iid` was rewritten in place (which may have grown fn->insts). */
static bool gvn_fold_range_logic(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                 PirInstId iid, PirOperand a, PirOperand b, bool is_or) {
    if (a.kind != PIR_OPER_VAL || b.kind != PIR_OPER_VAL ||
        a.u.val >= ctx->fn->values.len || b.u.val >= ctx->fn->values.len) {
        return false;
    }
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
    PirInst *ins = &ctx->fn->insts.data[iid];
    bool is_i8_op = pir_type_eq(ins->ty, i8_ty);
    PirInstId da_id = ctx->fn->values.data[a.u.val].def_inst;
    PirInstId db_id = ctx->fn->values.data[b.u.val].def_inst;
    if (!is_i8_op && da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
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
    if (da_id == PIR_INVALID_ID || db_id == PIR_INVALID_ID) return false;

    PirOperand x0, x1;
    PirType t0, t1;
    uint32_t xb0 = 0u, xb1 = 0u;
    uint64_t b0 = 0u, b1 = 0u;
    bool lo0 = false, lo1 = false, s0 = false, s1 = false;
    if (!gvn_extract_range_bound_ex(ctx, &ctx->fn->insts.data[da_id], is_or, &x0, &t0, &xb0, &b0, &lo0, &s0) ||
        !gvn_extract_range_bound_ex(ctx, &ctx->fn->insts.data[db_id], is_or, &x1, &t1, &xb1, &b1, &lo1, &s1) ||
        x0.u.val != x1.u.val || !pir_type_eq(t0, t1) || s0 != s1 || lo0 == lo1) {
        return false;
    }

    uint64_t lo_u = lo0 ? b0 : b1;
    uint64_t hi_u = lo0 ? b1 : b0;
    uint64_t xm = pir_mask_bits(xb0);
    bool ordered = s0 ? (pir_sext_bits(lo_u, xb0) <= pir_sext_bits(hi_u, xb0)) : (lo_u <= hi_u);
    uint64_t span = (hi_u - lo_u) & xm;
    if (!ordered || span >= xm) return false;

    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
    PirOpcode cmp_op = is_or ? PIR_OP_CMP_GT_U : PIR_OP_CMP_LE_U;
    PirOperand cmp_lhs = x0;
    uint64_t cmp_rhs = span;
    if (span == 0u) {
        cmp_op = is_or ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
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
        dp.flags = PIR_FLAG_NONE;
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
    if (is_i8_op) {
        ins = &ctx->fn->insts.data[iid];
        ins->op          = cmp_op;
        ins->ty          = t0;
        ins->flags       = PIR_FLAG_NONE;
        ins->operands[0] = cmp_lhs;
        ins->operands[1] = make_canon_imm(cmp_rhs, xb0, t0);
        return true;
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
    return true;
}

/* Integer binary identities, rotate idiom, mask elimination, and strength reduction. */
static PirValueId gvn_emit_const_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                        PirType ty, uint64_t val,
                                        uint32_t sline, uint32_t sloc, const char *pfx) {
    PirValueId v = pir_fn_new_val(ctx->mod, ctx->fn, pfx, ty, blk_id, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst ni = pir_make_inst(PIR_OP_CONST, ty, sline, sloc);
    ni.operand_count = 1u;
    ni.operands      = pir_alloc_ops(ctx->mod, 1u);
    ni.operands[0]   = pir_op_imm_i(val, false, ty);
    ni.results[0]    = v;
    gvn_insert_inst_before(ctx, blk_id, j_io, ni);
    if (v < ctx->nvals) {
        ctx->consts[v].is_int = true;
        ctx->consts[v].bits   = val;
    }
    return v;
}

static PirValueId gvn_emit_un_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                     PirOpcode op, PirType res_ty, PirOperand src,
                                     uint32_t sline, uint32_t sloc, const char *pfx) {
    PirValueId v = pir_fn_new_val(ctx->mod, ctx->fn, pfx, res_ty, blk_id, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst ni = pir_make_inst(op, res_ty, sline, sloc);
    ni.flags         = PIR_FLAG_NONE;
    ni.operand_count = 1u;
    ni.operands      = pir_alloc_ops(ctx->mod, 1u);
    ni.operands[0]   = src;
    ni.results[0]    = v;
    gvn_insert_inst_before(ctx, blk_id, j_io, ni);
    return v;
}

static PirValueId gvn_emit_bin_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                      PirOpcode op, PirType inst_ty, PirType res_ty,
                                      uint32_t flags, PirOperand lhs, PirOperand rhs,
                                      uint32_t sline, uint32_t sloc, const char *pfx) {
    PirValueId v = pir_fn_new_val(ctx->mod, ctx->fn, pfx, res_ty, blk_id, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst ni = pir_make_inst(op, inst_ty, sline, sloc);
    ni.flags         = flags;
    ni.operand_count = 2u;
    ni.operands      = pir_alloc_ops(ctx->mod, 2u);
    ni.operands[0]   = lhs;
    ni.operands[1]   = rhs;
    ni.results[0]    = v;
    gvn_insert_inst_before(ctx, blk_id, j_io, ni);
    return v;
}

/* Hacker's Delight Fig 10-2: unsigned magic multiplier for n / d (3 <= d < 2^(bits-1), non-pow2). */
static bool gvn_magic_u(uint64_t d, uint32_t bits, uint64_t *out_m, uint32_t *out_s, bool *out_add) {
    if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
    uint64_t mask  = pir_mask_bits(bits);
    uint64_t two_p = UINT64_C(1) << (bits - 1u);
    d &= mask;
    if (d < 3u || d >= two_p || (d & (d - 1u)) == 0u) return false;

    uint64_t neg_d = (UINT64_C(0) - d) & mask;
    uint64_t nc    = (mask - (neg_d % d)) & mask;
    uint32_t p     = bits - 1u;
    bool add_ind   = false;

    uint64_t q1 = two_p / nc;
    uint64_t r1 = two_p - q1 * nc;
    uint64_t q2 = (two_p - 1u) / d;
    uint64_t r2 = (two_p - 1u) - q2 * d;
    uint64_t delta;
    do {
        p++;
        if (r1 >= nc - r1) {
            q1 = ((q1 << 1u) + 1u) & mask;
            r1 = r1 - (nc - r1);
        } else {
            q1 = (q1 << 1u) & mask;
            r1 = r1 << 1u;
        }
        if (r2 + 1u >= d - r2) {
            if (q2 >= two_p - 1u) add_ind = true;
            q2 = ((q2 << 1u) + 1u) & mask;
            r2 = (r2 + 1u) - (d - r2);
        } else {
            if (q2 >= two_p) add_ind = true;
            q2 = (q2 << 1u) & mask;
            r2 = (r2 << 1u) + 1u;
        }
        delta = d - 1u - r2;
    } while (p < 2u * bits && (q1 < delta || (q1 == delta && r1 == 0u)));

    *out_m   = (q2 + 1u) & mask;
    *out_s   = p - bits;
    *out_add = add_ind;
    return (!add_ind || *out_s >= 1u) && *out_s < bits;
}

/* Hacker's Delight Fig 10-1: signed magic multiplier for n / d (|d| >= 3, non-pow2). */
static bool gvn_magic_s(int64_t d, uint32_t bits, uint64_t *out_m, uint32_t *out_s) {
    if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
    uint64_t mask  = pir_mask_bits(bits);
    uint64_t two_p = UINT64_C(1) << (bits - 1u);
    uint64_t du    = (uint64_t)d & mask;
    uint64_t ad    = (d < 0) ? ((UINT64_C(0) - du) & mask) : du;
    if (ad < 3u || ad >= two_p || (ad & (ad - 1u)) == 0u) return false;

    uint64_t t   = two_p + (du >> (bits - 1u));
    uint64_t anc = (t - 1u - (t % ad)) & mask;
    uint32_t p   = bits - 1u;
    uint64_t q1  = two_p / anc;
    uint64_t r1  = two_p - q1 * anc;
    uint64_t q2  = two_p / ad;
    uint64_t r2  = two_p - q2 * ad;
    uint64_t delta;
    do {
        p++;
        q1 = (q1 << 1u) & mask;
        r1 = r1 << 1u;
        if (r1 >= anc) {
            q1 = (q1 + 1u) & mask;
            r1 -= anc;
        }
        q2 = (q2 << 1u) & mask;
        r2 = r2 << 1u;
        if (r2 >= ad) {
            q2 = (q2 + 1u) & mask;
            r2 -= ad;
        }
        delta = ad - r2;
    } while (p < 2u * bits && (q1 < delta || (q1 == delta && r1 == 0u)));

    uint64_t m = (q2 + 1u) & mask;
    if (d < 0) m = (UINT64_C(0) - m) & mask;
    *out_m = m;
    *out_s = p - bits;
    return *out_s < bits;
}

static PirValueId gvn_emit_mul_wide_hi(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                       PirOpcode op, PirType ty,
                                       PirOperand lhs, PirOperand rhs,
                                       uint32_t sline, uint32_t sloc) {
    PirValueId vlo = pir_fn_new_val(ctx->mod, ctx->fn, "mwl", ty, blk_id, PIR_INVALID_ID, 0u);
    PirValueId vhi = pir_fn_new_val(ctx->mod, ctx->fn, "mwh", ty, blk_id, PIR_INVALID_ID, 1u);
    gvn_grow_vals(ctx);
    PirInst mw = pir_make_inst(op, ty, sline, sloc);
    mw.flags         = PIR_FLAG_NONE;
    mw.operand_count = 2u;
    mw.operands      = pir_alloc_ops(ctx->mod, 2u);
    mw.operands[0]   = lhs;
    mw.operands[1]   = rhs;
    mw.results[0]    = vlo;
    mw.results[1]    = vhi;
    mw.result_count  = 2u;
    gvn_insert_inst_before(ctx, blk_id, j_io, mw);
    return vhi;
}

/* Emit narrow unsigned Granlund-Montgomery constant div/rem in i32 (nbits <= 16).
 * Returns true if the instruction was rewritten; *out_killed is true when the
 * original instruction was aliased & neutralized. */
static bool gvn_emit_narrow_udiv_gm(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                    PirInstId iid, PirValueId res,
                                    PirOperand a, uint32_t bits, uint32_t nbits,
                                    uint64_t div_u, bool is_rem, bool *out_killed) {
    uint64_t magic = 0u;
    uint32_t sh = 0u;
    bool add_ind = false;
    if (!gvn_magic_u(div_u, nbits, &magic, &sh, &add_ind)) return false;

    const PirInst *ins0 = &ctx->fn->insts.data[iid];
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    uint32_t sline = ins0->src_line, sloc = ins0->loc_idx;

    PirOperand a32 = a;
    if (bits < 32u) {
        PirValueId az = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_ZEXT, ti32, a, sline, sloc, "duz");
        a32 = pir_op_val(az, ti32);
    }
    PirValueId mv = gvn_emit_const_before(ctx, blk_id, j_io, ti32, magic, sline, sloc, "dum");
    PirValueId prod = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ti32, ti32, PIR_FLAG_NONE,
                                          a32, pir_op_val(mv, ti32), sline, sloc, "dumul");
    PirValueId q32;
    if (!add_ind) {
        q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ti32, ti32, PIR_FLAG_NONE,
                                  pir_op_val(prod, ti32), pir_op_imm_i(nbits + sh, false, ti32),
                                  sline, sloc, "duq");
    } else {
        /* When nbits <= 16 in i32, a32 + hi < 2^17 cannot overflow i32, so
         * (a32 + hi) >> sh replaces the 4-op overflow-free average sequence. */
        PirValueId hi = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ti32, ti32, PIR_FLAG_NONE,
                                            pir_op_val(prod, ti32), pir_op_imm_i(nbits, false, ti32),
                                            sline, sloc, "duhi");
        PirValueId sum = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ti32, ti32, PIR_FLAG_NONE,
                                             a32, pir_op_val(hi, ti32), sline, sloc, "dusum");
        q32 = (sh > 0u)
            ? gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ti32, ti32, PIR_FLAG_NONE,
                                  pir_op_val(sum, ti32), pir_op_imm_i(sh, false, ti32),
                                  sline, sloc, "duq")
            : sum;
    }

    if (is_rem) {
        PirValueId dv = gvn_emit_const_before(ctx, blk_id, j_io, ti32, div_u, sline, sloc, "dud");
        PirValueId qp = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ti32, ti32, PIR_FLAG_NONE,
                                            pir_op_val(q32, ti32), pir_op_val(dv, ti32),
                                            sline, sloc, "dup");
        if (bits == 32u) {
            PirInst *ins = &ctx->fn->insts.data[iid];
            ins->op          = PIR_OP_SUB;
            ins->flags       = PIR_FLAG_NONE;
            ins->operands[0] = a32;
            ins->operands[1] = pir_op_val(qp, ti32);
            *out_killed = false;
            return true;
        }
        PirValueId r32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ti32, ti32, PIR_FLAG_NONE,
                                             a32, pir_op_val(qp, ti32), sline, sloc, "dur");
        PirInst *ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_TRUNC;
        ins->flags         = PIR_FLAG_NONE;
        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
        ins->operands[0]   = pir_op_val(r32, ti32);
        ins->operand_count = 1u;
        *out_killed = false;
        return true;
    }

    PirInst *ins = &ctx->fn->insts.data[iid];
    if (bits < 32u) {
        ins->op            = PIR_OP_TRUNC;
        ins->flags         = PIR_FLAG_NONE;
        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
        ins->operands[0]   = pir_op_val(q32, ti32);
        ins->operand_count = 1u;
        *out_killed = false;
        return true;
    }
    gvn_alias_and_neutralize(ctx, ins, res, q32);
    *out_killed = true;
    return true;
}

static bool gvn_strip_inner_mask(GvnCtx *ctx, PirOperand *op, uint64_t mval, uint32_t bits) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= ctx->nvals) return false;
    PirValueId v = resolve_alias(ctx, op->u.val);
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *di = &ctx->fn->insts.data[did];
    if (di->op == PIR_OP_AND && di->operand_count == 2u && pir_type_eq(di->ty, op->type)) {
        uint64_t c0 = 0u, c1 = 0u;
        if (di->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, di->operands[1], bits, &c1) &&
            (c1 & mval) == mval) {
            *op = di->operands[0];
            op->u.val = resolve_alias(ctx, op->u.val);
            if (ctx->use_counts && op->u.val < ctx->nvals) ctx->use_counts[op->u.val]++;
            return true;
        }
        if (di->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, di->operands[0], bits, &c0) &&
            (c0 & mval) == mval) {
            *op = di->operands[1];
            op->u.val = resolve_alias(ctx, op->u.val);
            if (ctx->use_counts && op->u.val < ctx->nvals) ctx->use_counts[op->u.val]++;
            return true;
        }
    }
    if ((di->op == PIR_OP_ZEXT || di->op == PIR_OP_SEXT) && di->operand_count == 1u &&
        di->operands[0].kind == PIR_OPER_VAL && di->operands[0].u.val < ctx->nvals) {
        PirValueId tv = resolve_alias(ctx, di->operands[0].u.val);
        PirType tty = ctx->fn->values.data[tv].type;
        uint32_t tbits = (tty.kind == PIR_TYPE_SCALAR)
                         ? pir_scalar_bits(tty.u.scalar, ctx->target ? ctx->target->ptr_bytes : 4u)
                         : 0u;
        if (tbits > 0u && tbits < bits && (mval & ~pir_mask_bits(tbits)) == 0u) {
            PirInstId tid = ctx->fn->values.data[tv].def_inst;
            if (tid != PIR_INVALID_ID) {
                const PirInst *ti = &ctx->fn->insts.data[tid];
                if (ti->op == PIR_OP_TRUNC && ti->operand_count == 1u &&
                    ti->operands[0].kind == PIR_OPER_VAL &&
                    pir_type_eq(ti->operands[0].type, op->type)) {
                    *op = ti->operands[0];
                    op->u.val = resolve_alias(ctx, op->u.val);
                    if (ctx->use_counts && op->u.val < ctx->nvals) ctx->use_counts[op->u.val]++;
                    return true;
                }
            }
        }
    }
    return false;
}

static PirOperand gvn_strip_rot_mask(GvnCtx *ctx, PirOperand op, uint32_t rot_bits) {
    uint64_t rmask = (uint64_t)(rot_bits - 1u);
    for (int depth = 0; depth < 4; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals) break;
        PirValueId v = resolve_alias(ctx, op.u.val);
        op.u.val = v;
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) break;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
            uint32_t dbits = pir_scalar_int_bits(d->ty);
            uint64_t c = 0u;
            if (dbits >= 8u && dbits <= 64u) {
                if (get_int_const(ctx, d->operands[1], dbits, &c) && (c & rmask) == rmask) {
                    op = d->operands[0];
                    continue;
                }
                if (get_int_const(ctx, d->operands[0], dbits, &c) && (c & rmask) == rmask) {
                    op = d->operands[1];
                    continue;
                }
            }
        }
        break;
    }
    return op;
}

static bool gvn_same_mod_rot_val(GvnCtx *ctx, PirOperand a, PirOperand b, uint32_t rot_bits) {
    a = gvn_strip_rot_mask(ctx, a, rot_bits);
    b = gvn_strip_rot_mask(ctx, b, rot_bits);
    if (a.kind != PIR_OPER_VAL || b.kind != PIR_OPER_VAL) return false;
    if (a.u.val == b.u.val) return true;
    /* Unwrap ZEXT/SEXT from >= 8-bit integers (rot_bits in {32,64} divides 2^8). */
    for (int pass = 0; pass < 2; ++pass) {
        PirOperand hi = (pass == 0) ? a : b;
        PirOperand lo = (pass == 0) ? b : a;
        if (hi.u.val >= ctx->nvals) continue;
        PirInstId did = ctx->fn->values.data[hi.u.val].def_inst;
        if (did == PIR_INVALID_ID) continue;
        const PirInst *d = &ctx->fn->insts.data[did];
        if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < ctx->nvals) {
            uint32_t sbits = pir_scalar_int_bits(ctx->fn->values.data[d->operands[0].u.val].type);
            if (sbits >= 8u) {
                PirOperand inner = gvn_strip_rot_mask(ctx, d->operands[0], rot_bits);
                if (inner.kind == PIR_OPER_VAL && inner.u.val == lo.u.val) return true;
            }
        }
    }
    return false;
}

/* Return true if neg_op === (-base_op) (mod rot_bits), where rot_bits is 32 or 64. */
static bool gvn_is_rot_complement(GvnCtx *ctx, PirOperand neg_op, PirOperand base_op,
                                  uint32_t rot_bits) {
    uint64_t rmask = (uint64_t)(rot_bits - 1u);
    PirOperand cur = gvn_strip_rot_mask(ctx, neg_op, rot_bits);
    for (int unwrap = 0; unwrap < 2; ++unwrap) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= ctx->nvals) return false;
        PirInstId did = ctx->fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->op == PIR_OP_SUB && d->operand_count == 2u && !has_trap_ovf_flag(d->flags)) {
            uint32_t sbits = pir_scalar_int_bits(d->ty);
            uint64_t c = 0u;
            if (sbits >= 8u && sbits <= 64u &&
                get_int_const(ctx, d->operands[0], sbits, &c) &&
                (c & rmask) == 0u) {
                return gvn_same_mod_rot_val(ctx, d->operands[1], base_op, rot_bits);
            }
            return false;
        }
        if (unwrap == 0 && (d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) &&
            d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL &&
            d->operands[0].u.val < ctx->nvals) {
            uint32_t sbits = pir_scalar_int_bits(ctx->fn->values.data[d->operands[0].u.val].type);
            if (sbits >= 8u) {
                cur = gvn_strip_rot_mask(ctx, d->operands[0], rot_bits);
                continue;
            }
        }
        break;
    }
    return false;
}

/* Contiguous bitfield descriptor: ((v >> b) & ((1<<w) - 1)) << k, with b+w <= bits, k+w <= bits. */
typedef struct {
    PirValueId v;
    uint32_t   b;
    uint32_t   k;
    uint32_t   w;
} GvnBitField;

static bool gvn_mask_contiguous_bits(uint64_t m, uint32_t bits, uint32_t *lo_out, uint32_t *w_out) {
    m &= pir_mask_bits(bits);
    if (m == 0u) return false;
    uint32_t lo = 0u;
    while (((m >> lo) & 1u) == 0u) lo++;
    uint64_t shifted = m >> lo;
    if ((shifted & (shifted + 1u)) != 0u) return false;
    uint32_t w = 0u;
    if (shifted == UINT64_MAX) {
        w = 64u;
    } else {
        while ((shifted >> w) != 0u) w++;
    }
    if (w == 0u || lo + w > bits) return false;
    *lo_out = lo;
    *w_out  = w;
    return true;
}

static bool gvn_extract_bitfield(GvnCtx *ctx, PirOperand op, PirType ty, uint32_t bits,
                                 GvnBitField *out) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals || bits < 8u || bits > 64u) return false;
    PirValueId cur_v = resolve_alias(ctx, op.u.val);
    PirInstId did = ctx->fn->values.data[cur_v].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (!pir_type_eq(d->ty, ty)) return false;

    uint32_t out_shl = 0u;
    uint32_t out_shr = 0u;
    if (d->op == PIR_OP_SHL && d->operand_count == 2u && (d->flags & PIR_FLAG_TRAP) == 0u &&
        d->operands[0].kind == PIR_OPER_VAL) {
        uint64_t sc = 0u;
        if (!get_int_const(ctx, d->operands[1], bits, &sc) || sc >= (uint64_t)bits) return false;
        out_shl = (uint32_t)sc;
        PirValueId iv = resolve_alias(ctx, d->operands[0].u.val);
        if (iv >= ctx->nvals) return false;
        PirInstId idid = ctx->fn->values.data[iv].def_inst;
        if (idid == PIR_INVALID_ID) {
            /* Plain shl(v, k): extracts low (bits - k) bits of v into [k, bits). */
            if (out_shl == 0u) return false;
            out->v = iv;
            out->b = 0u;
            out->k = out_shl;
            out->w = bits - out_shl;
            return true;
        }
        const PirInst *id = &ctx->fn->insts.data[idid];
        if (!pir_type_eq(id->ty, ty)) return false;
        if (id->op == PIR_OP_AND || id->op == PIR_OP_SHR) {
            d = id;
        } else {
            if (out_shl == 0u) return false;
            out->v = iv;
            out->b = 0u;
            out->k = out_shl;
            out->w = bits - out_shl;
            return true;
        }
    } else if (d->op == PIR_OP_SHR && d->operand_count == 2u && (d->flags & PIR_FLAG_TRAP) == 0u &&
               d->operands[0].kind == PIR_OPER_VAL) {
        uint64_t sc = 0u;
        if (!get_int_const(ctx, d->operands[1], bits, &sc) || sc >= (uint64_t)bits) return false;
        PirValueId iv = resolve_alias(ctx, d->operands[0].u.val);
        if (iv >= ctx->nvals) return false;
        PirInstId idid = ctx->fn->values.data[iv].def_inst;
        if (idid != PIR_INVALID_ID && ctx->fn->insts.data[idid].op == PIR_OP_AND &&
            pir_type_eq(ctx->fn->insts.data[idid].ty, ty)) {
            out_shr = (uint32_t)sc;
            d = &ctx->fn->insts.data[idid];
        } else {
            /* Plain shr(v, b): extracts bits [b, bits) to [0, bits - b). */
            if (sc == 0u) return false;
            out->v = iv;
            out->b = (uint32_t)sc;
            out->k = 0u;
            out->w = bits - (uint32_t)sc;
            return true;
        }
    }

    /* Case A: shl(shr(v, b), k) without mask */
    if (d->op == PIR_OP_SHR && d->operand_count == 2u && (d->flags & PIR_FLAG_TRAP) == 0u &&
        d->operands[0].kind == PIR_OPER_VAL && out_shr == 0u) {
        uint64_t sc = 0u;
        if (!get_int_const(ctx, d->operands[1], bits, &sc) || sc >= (uint64_t)bits) return false;
        uint32_t b_sh = (uint32_t)sc;
        uint32_t w_eff = (b_sh >= out_shl) ? (bits - b_sh) : (bits - out_shl);
        if (w_eff == 0u) return false;
        out->v = resolve_alias(ctx, d->operands[0].u.val);
        out->b = b_sh;
        out->k = out_shl;
        out->w = w_eff;
        return true;
    }

    /* Case B: [shl/shr](and(inner, mask), out_sh) */
    if (d->op != PIR_OP_AND || d->operand_count != 2u) return false;
    PirOperand inner_op;
    uint64_t mc = 0u;
    if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], bits, &mc)) {
        inner_op = d->operands[0];
    } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], bits, &mc)) {
        inner_op = d->operands[1];
    } else {
        return false;
    }
    uint32_t m_lo = 0u, m_w = 0u;
    if (!gvn_mask_contiguous_bits(mc, bits, &m_lo, &m_w)) return false;

    /* Adjust mask window for outer shift (out_shl or out_shr). */
    uint32_t f_src_lo = m_lo;
    uint32_t f_dst_lo = m_lo;
    uint32_t f_w      = m_w;
    if (out_shl > 0u) {
        if (f_dst_lo + out_shl >= bits) return false;
        f_dst_lo += out_shl;
        if (f_dst_lo + f_w > bits) f_w = bits - f_dst_lo;
    } else if (out_shr > 0u) {
        if (out_shr >= f_src_lo + f_w) return false;
        if (out_shr > f_src_lo) {
            uint32_t drop = out_shr - f_src_lo;
            f_src_lo += drop;
            f_w      -= drop;
            f_dst_lo  = 0u;
        } else {
            f_dst_lo = f_src_lo - out_shr;
        }
    }
    if (f_w == 0u) return false;

    PirValueId iv = resolve_alias(ctx, inner_op.u.val);
    if (iv >= ctx->nvals) return false;
    PirInstId idid = ctx->fn->values.data[iv].def_inst;
    if (idid != PIR_INVALID_ID) {
        const PirInst *id = &ctx->fn->insts.data[idid];
        if (id->op == PIR_OP_SHR && id->operand_count == 2u && (id->flags & PIR_FLAG_TRAP) == 0u &&
            pir_type_eq(id->ty, ty) && id->operands[0].kind == PIR_OPER_VAL) {
            uint64_t isc = 0u;
            if (get_int_const(ctx, id->operands[1], bits, &isc) && isc < (uint64_t)bits) {
                uint32_t in_shr = (uint32_t)isc;
                if (f_src_lo + in_shr + f_w <= bits) {
                    out->v = resolve_alias(ctx, id->operands[0].u.val);
                    out->b = f_src_lo + in_shr;
                    out->k = f_dst_lo;
                    out->w = f_w;
                    return true;
                }
            }
        } else if (id->op == PIR_OP_SHL && id->operand_count == 2u && (id->flags & PIR_FLAG_TRAP) == 0u &&
                   pir_type_eq(id->ty, ty) && id->operands[0].kind == PIR_OPER_VAL) {
            uint64_t isc = 0u;
            if (get_int_const(ctx, id->operands[1], bits, &isc) && isc < (uint64_t)bits) {
                uint32_t in_shl = (uint32_t)isc;
                if (f_src_lo >= in_shl) {
                    out->v = resolve_alias(ctx, id->operands[0].u.val);
                    out->b = f_src_lo - in_shl;
                    out->k = f_dst_lo;
                    out->w = f_w;
                    return true;
                }
            }
        }
    }
    out->v = iv;
    out->b = f_src_lo;
    out->k = f_dst_lo;
    out->w = f_w;
    return true;
}

static bool gvn_merge_bitfields(const GvnBitField *f1, const GvnBitField *f2, uint32_t bits,
                                GvnBitField *out) {
    if (f1->v != f2->v) return false;
    /* Matching shift delta: k1 - b1 == k2 - b2 <=> k1 + b2 == k2 + b1. */
    if (f1->k + f2->b != f2->k + f1->b) return false;
    /* Adjacent or overlapping intervals [b1, b1+w1) and [b2, b2+w2). */
    if (f1->b > f2->b + f2->w || f2->b > f1->b + f1->w) return false;
    uint32_t b_lo  = (f1->b < f2->b) ? f1->b : f2->b;
    uint32_t b_hi1 = f1->b + f1->w;
    uint32_t b_hi2 = f2->b + f2->w;
    uint32_t b_hi  = (b_hi1 > b_hi2) ? b_hi1 : b_hi2;
    uint32_t k_lo  = (f1->k < f2->k) ? f1->k : f2->k;
    uint32_t w_new = b_hi - b_lo;
    if (w_new == 0u || b_lo + w_new > bits || k_lo + w_new > bits) return false;
    out->v = f1->v;
    out->b = b_lo;
    out->k = k_lo;
    out->w = w_new;
    return true;
}

static PirOperand gvn_emit_bitfield_before(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                           PirType ty, uint32_t bits, const GvnBitField *bf,
                                           uint32_t sline, uint32_t sloc) {
    PirOperand vop = pir_op_val(bf->v, ty);
    if (bf->w == bits && bf->b == 0u && bf->k == 0u) {
        return vop;
    }
    uint64_t m = (bf->w == bits) ? pir_mask_bits(bits) : ((UINT64_C(1) << bf->w) - 1u);
    if (bf->k == bf->b) {
        uint64_t m_sh = (m << bf->b) & pir_mask_bits(bits);
        PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                            vop, pir_op_imm_i(m_sh, false, ty), sline, sloc, "bfm");
        return pir_op_val(av, ty);
    }
    if (bf->k > bf->b) {
        uint32_t d = bf->k - bf->b;
        if (bf->b == 0u && bf->k + bf->w == bits) {
            PirValueId sv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                                vop, pir_op_imm_i((uint64_t)bf->k, false, ty),
                                                sline, sloc, "bfs");
            return pir_op_val(sv, ty);
        }
        uint64_t m_b = (m << bf->b) & pir_mask_bits(bits);
        if (bf->b == 0u || fits_target_imm_for_op(ctx->target, PIR_OP_AND, m_b, bits)) {
            PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                                vop, pir_op_imm_i(m_b, false, ty), sline, sloc, "bfm");
            PirValueId sv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                                pir_op_val(av, ty), pir_op_imm_i((uint64_t)d, false, ty),
                                                sline, sloc, "bfs");
            return pir_op_val(sv, ty);
        }
        PirValueId rv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                            vop, pir_op_imm_i((uint64_t)bf->b, false, ty),
                                            sline, sloc, "bfr");
        PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(rv, ty), pir_op_imm_i(m, false, ty),
                                            sline, sloc, "bfm");
        PirValueId sv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(av, ty), pir_op_imm_i((uint64_t)bf->k, false, ty),
                                            sline, sloc, "bfs");
        return pir_op_val(sv, ty);
    }
    /* bf->k < bf->b */
    uint32_t d = bf->b - bf->k;
    if (bf->k == 0u) {
        PirValueId rv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                            vop, pir_op_imm_i((uint64_t)bf->b, false, ty),
                                            sline, sloc, "bfr");
        if (bf->b + bf->w == bits) {
            return pir_op_val(rv, ty);
        }
        PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(rv, ty), pir_op_imm_i(m, false, ty),
                                            sline, sloc, "bfm");
        return pir_op_val(av, ty);
    }
    if (bf->b + bf->w == bits) {
        PirValueId rv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                            vop, pir_op_imm_i((uint64_t)bf->b, false, ty),
                                            sline, sloc, "bfr");
        PirValueId sv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(rv, ty), pir_op_imm_i((uint64_t)bf->k, false, ty),
                                            sline, sloc, "bfs");
        return pir_op_val(sv, ty);
    }
    uint64_t m_k = (m << bf->k) & pir_mask_bits(bits);
    if (fits_target_imm_for_op(ctx->target, PIR_OP_AND, m_k, bits)) {
        PirValueId rv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                            vop, pir_op_imm_i((uint64_t)d, false, ty),
                                            sline, sloc, "bfr");
        PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(rv, ty), pir_op_imm_i(m_k, false, ty),
                                            sline, sloc, "bfm");
        return pir_op_val(av, ty);
    }
    PirValueId rv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                        vop, pir_op_imm_i((uint64_t)bf->b, false, ty),
                                        sline, sloc, "bfr");
    PirValueId av = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                        pir_op_val(rv, ty), pir_op_imm_i(m, false, ty),
                                        sline, sloc, "bfm");
    PirValueId sv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHL, ty, ty, PIR_FLAG_NONE,
                                        pir_op_val(av, ty), pir_op_imm_i((uint64_t)bf->k, false, ty),
                                        sline, sloc, "bfs");
    return pir_op_val(sv, ty);
}

/* Adjacent bit-OR combining:
 *   or(bf1, bf2)            -> merged_bf
 *   or(or(x, bf1), bf2)     -> or(x, merged_bf)
 * Returns true if `ins` was aliased/eliminated (caller should return true),
 * sets `*rewrote_out = true` if `ins` was modified in place. */
static bool gvn_try_combine_bitfield_or(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                        PirInstId iid, PirValueId res, uint32_t bits,
                                        bool *rewrote_out) {
    *rewrote_out = false;
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_OR || ins->operand_count != 2u || bits < 8u || bits > 64u) return false;
    PirType ty = ins->ty;
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
    PirOperand op0 = ins->operands[0];
    PirOperand op1 = ins->operands[1];

    /* Shape 1: direct or(bf1, bf2) */
    GvnBitField bf0, bf1, merged;
    if (gvn_extract_bitfield(ctx, op0, ty, bits, &bf0) &&
        gvn_extract_bitfield(ctx, op1, ty, bits, &bf1) &&
        gvn_merge_bitfields(&bf0, &bf1, bits, &merged)) {
        PirOperand m_op = gvn_emit_bitfield_before(ctx, blk_id, j_io, ty, bits, &merged, sline, sloc);
        if (m_op.kind == PIR_OPER_VAL) {
            gvn_set_alias(ctx, res, m_op.u.val);
            *rewrote_out = true;
            return true;
        }
        return false;
    }

    /* Shape 2: or(or(x, bf1), bf2) in any commutative operand order */
    for (int outer_side = 0; outer_side < 2; ++outer_side) {
        PirOperand or_cand = (outer_side == 0) ? op0 : op1;
        PirOperand bf_cand = (outer_side == 0) ? op1 : op0;
        if (or_cand.kind != PIR_OPER_VAL || or_cand.u.val >= ctx->nvals) continue;
        GvnBitField f_outer;
        if (!gvn_extract_bitfield(ctx, bf_cand, ty, bits, &f_outer)) continue;
        PirValueId ov = resolve_alias(ctx, or_cand.u.val);
        PirInstId odid = ctx->fn->values.data[ov].def_inst;
        if (odid == PIR_INVALID_ID) continue;
        const PirInst *od = &ctx->fn->insts.data[odid];
        if (od->op != PIR_OP_OR || od->operand_count != 2u || !pir_type_eq(od->ty, ty)) continue;
        for (int inner_side = 0; inner_side < 2; ++inner_side) {
            PirOperand x_op = od->operands[inner_side];
            PirOperand f_in_op = od->operands[1 - inner_side];
            GvnBitField f_inner;
            if (!gvn_extract_bitfield(ctx, f_in_op, ty, bits, &f_inner)) continue;
            if (!gvn_merge_bitfields(&f_inner, &f_outer, bits, &merged)) continue;
            if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
                x_op.u.val = resolve_alias(ctx, x_op.u.val);
            }
            PirOperand m_op = gvn_emit_bitfield_before(ctx, blk_id, j_io, ty, bits, &merged, sline, sloc);
            ins = &ctx->fn->insts.data[iid];
            ins->op            = PIR_OP_OR;
            ins->flags         = PIR_FLAG_NONE;
            ins->operands[0]   = x_op;
            ins->operands[1]   = m_op;
            ctx->changed       = true;
            *rewrote_out       = true;
            return false;
        }
    }
    return false;
}

/* Fold chains of disjoint bitfield updates on i32/i64:
 *   ((((x & ~M1) | y1) & ~M2) | y2) ...
 * When the combined cleared masks cover the entire width (demanded == 0), eliminates
 * the dead base `x` and all intermediate `and(~mask)` clears, emitting a clean OR tree
 * of only the surviving bitfield terms (e.g. RGBA byte packing).
 * When `demanded != 0` and >= 2 single-use clears collapse into a single target-legal
 * `and(x, demanded)` mask (e.g. updating 3 of 4 bytes), merges the clears into one. */
static bool gvn_try_fold_disjoint_bitfield_chain(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                                 PirInstId iid, PirValueId res, uint32_t bits,
                                                 bool *rewrote_out) {
    *rewrote_out = false;
    if (!ctx->aggressive || (bits != 32u && bits != 64u)) return false;
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_OR || ins->operand_count != 2u) return false;
    PirType ty = ins->ty;
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
    uint64_t tmask = pir_mask_bits(bits);

    PirOperand terms[12];
    uint32_t nterms = 0u;
    uint64_t demanded = tmask;
    uint32_t saw_and = 0u;
    bool all_single_use = true;
    PirOperand base_op;
    memset(&base_op, 0, sizeof(base_op));
    bool has_base = false;

    const PirInst *cur_ins = ins;
    bool is_root = true;

    for (uint32_t step = 0u; step < 24u && demanded != 0u; ++step) {
        if (cur_ins->op == PIR_OP_AND && cur_ins->operand_count == 2u &&
            pir_type_eq(cur_ins->ty, ty)) {
            uint64_t kc = 0u;
            PirOperand u_op;
            bool ok_and = false;
            if (cur_ins->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, cur_ins->operands[1], bits, &kc)) {
                u_op = cur_ins->operands[0];
                ok_and = true;
            } else if (cur_ins->operands[1].kind == PIR_OPER_VAL &&
                       get_int_const(ctx, cur_ins->operands[0], bits, &kc)) {
                u_op = cur_ins->operands[1];
                ok_and = true;
            }
            if (!ok_and) {
                if (!is_root) {
                    base_op = pir_op_val(cur_ins->results[0], ty);
                    has_base = true;
                }
                break;
            }
            if (!is_root && ctx->use_counts && cur_ins->results[0] < ctx->nvals &&
                ctx->use_counts[cur_ins->results[0]] > 1u) {
                all_single_use = false;
            }
            demanded &= (kc & tmask);
            saw_and++;
            if (demanded == 0u) break;

            PirValueId uv = resolve_alias(ctx, u_op.u.val);
            u_op.u.val = uv;
            PirInstId udid = (uv < ctx->fn->values.len) ? ctx->fn->values.data[uv].def_inst : PIR_INVALID_ID;
            if (udid != PIR_INVALID_ID &&
                (ctx->fn->insts.data[udid].op == PIR_OP_AND ||
                 ctx->fn->insts.data[udid].op == PIR_OP_OR) &&
                pir_type_eq(ctx->fn->insts.data[udid].ty, ty)) {
                cur_ins = &ctx->fn->insts.data[udid];
                is_root = false;
                continue;
            }
            base_op = u_op;
            has_base = true;
            break;
        }

        if (cur_ins->op == PIR_OP_OR && cur_ins->operand_count == 2u &&
            pir_type_eq(cur_ins->ty, ty)) {
            if (!is_root && ctx->use_counts && cur_ins->results[0] < ctx->nvals &&
                ctx->use_counts[cur_ins->results[0]] > 1u) {
                all_single_use = false;
            }
            PirOperand lop = cur_ins->operands[0];
            PirOperand rop = cur_ins->operands[1];
            if (lop.kind == PIR_OPER_VAL && lop.u.val < ctx->nvals) {
                lop.u.val = resolve_alias(ctx, lop.u.val);
            }
            if (rop.kind == PIR_OPER_VAL && rop.u.val < ctx->nvals) {
                rop.u.val = resolve_alias(ctx, rop.u.val);
            }
            uint64_t nz_l = (~gvn_known_zero_bits_op(ctx, lop, bits, 0)) & tmask;
            uint64_t nz_r = (~gvn_known_zero_bits_op(ctx, rop, bits, 0)) & tmask;
            uint64_t drop_mask = (~demanded) & tmask;

            bool l_is_chain = false;
            bool r_is_chain = false;
            if (lop.kind == PIR_OPER_VAL && lop.u.val < ctx->fn->values.len) {
                PirInstId ldid = ctx->fn->values.data[lop.u.val].def_inst;
                if (ldid != PIR_INVALID_ID &&
                    (ctx->fn->insts.data[ldid].op == PIR_OP_AND ||
                     ctx->fn->insts.data[ldid].op == PIR_OP_OR) &&
                    pir_type_eq(ctx->fn->insts.data[ldid].ty, ty)) {
                    l_is_chain = true;
                }
            }
            if (rop.kind == PIR_OPER_VAL && rop.u.val < ctx->fn->values.len) {
                PirInstId rdid = ctx->fn->values.data[rop.u.val].def_inst;
                if (rdid != PIR_INVALID_ID &&
                    (ctx->fn->insts.data[rdid].op == PIR_OP_AND ||
                     ctx->fn->insts.data[rdid].op == PIR_OP_OR) &&
                    pir_type_eq(ctx->fn->insts.data[rdid].ty, ty)) {
                    r_is_chain = true;
                }
            }

            /* Prefer stepping into a chain side whose sibling `y` fits cleanly inside `demanded`
             * (or is completely dead under `demanded`). */
            bool r_ok_term = ((nz_r & demanded) == 0u || (nz_r & drop_mask) == 0u);
            bool l_ok_term = ((nz_l & demanded) == 0u || (nz_l & drop_mask) == 0u);
            int pick = -1; /* 0 => step into L, keep R; 1 => step into R, keep L */
            if (l_is_chain && r_ok_term && !(r_is_chain && l_ok_term)) {
                pick = 0;
            } else if (r_is_chain && l_ok_term && !(l_is_chain && r_ok_term)) {
                pick = 1;
            } else if (l_is_chain && r_is_chain && l_ok_term && r_ok_term) {
                /* Prefer stepping into AND over OR, or wider nz mask as the chain. */
                PirOpcode l_op = ctx->fn->insts.data[ctx->fn->values.data[lop.u.val].def_inst].op;
                PirOpcode r_op = ctx->fn->insts.data[ctx->fn->values.data[rop.u.val].def_inst].op;
                if (l_op == PIR_OP_AND && r_op != PIR_OP_AND) pick = 0;
                else if (r_op == PIR_OP_AND && l_op != PIR_OP_AND) pick = 1;
                else pick = 0;
            }

            if (pick >= 0) {
                PirOperand prev_op = (pick == 0) ? lop : rop;
                PirOperand term_op = (pick == 0) ? rop : lop;
                uint64_t   term_nz = (pick == 0) ? nz_r : nz_l;
                if ((term_nz & demanded) != 0u) {
                    if (nterms >= 12u) return false;
                    terms[nterms++] = term_op;
                }
                PirInstId pdid = ctx->fn->values.data[prev_op.u.val].def_inst;
                cur_ins = &ctx->fn->insts.data[pdid];
                is_root = false;
                continue;
            }

            /* Bottom OR leaf: if both sides fit inside `demanded`, collect both and finish. */
            if (l_ok_term && r_ok_term) {
                if ((nz_r & demanded) != 0u) {
                    if (nterms >= 12u) return false;
                    terms[nterms++] = rop;
                }
                if ((nz_l & demanded) != 0u) {
                    if (nterms >= 12u) return false;
                    terms[nterms++] = lop;
                }
                demanded = 0u;
                break;
            }

            if (!is_root) {
                base_op = pir_op_val(cur_ins->results[0], ty);
                has_base = true;
            }
            break;
        }

        break;
    }

    if (saw_and == 0u) return false;

    if (demanded != 0u && has_base) {
        uint64_t nz_base = (~gvn_known_zero_bits_op(ctx, base_op, bits, 0)) & tmask;
        if ((nz_base & demanded) == 0u) {
            demanded = 0u;
            has_base = false;
        } else if ((nz_base & ((~demanded) & tmask)) == 0u) {
            if (nterms >= 12u) return false;
            terms[nterms++] = base_op;
            demanded = 0u;
            has_base = false;
        }
    }

    bool full_cover = (demanded == 0u && saw_and >= 1u);
    bool partial_merge = (demanded != 0u && has_base && saw_and >= 2u &&
                          all_single_use && nterms >= 2u &&
                          fits_target_imm_for_op(ctx->target, PIR_OP_AND, demanded, bits));
    if (!full_cover && !partial_merge) return false;
    if (full_cover && !all_single_use && nterms >= 3u) return false;

    /* Reverse terms to original program order and fold constant terms together. */
    PirOperand final_terms[13];
    uint32_t nf = 0u;
    uint64_t const_acc = 0u;
    for (uint32_t k = nterms; k > 0u; --k) {
        PirOperand t = terms[k - 1u];
        uint64_t tc = 0u;
        if (get_int_const(ctx, t, bits, &tc)) {
            const_acc |= (tc & tmask);
        } else {
            final_terms[nf++] = t;
        }
    }

    if (partial_merge) {
        PirValueId bv = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                            base_op, pir_op_imm_i(demanded, false, ty),
                                            sline, sloc, "bf_clr");
        /* Place masked base first in final_terms. */
        for (uint32_t k = nf; k > 0u; --k) final_terms[k] = final_terms[k - 1u];
        final_terms[0] = pir_op_val(bv, ty);
        nf++;
    }
    if (const_acc != 0u) {
        final_terms[nf++] = pir_op_imm_i(const_acc, false, ty);
    }

    ins = &ctx->fn->insts.data[iid];
    if (nf == 0u) {
        rewrite_to_const_int(ctx, ins, 0u, ty);
        *rewrote_out = true;
        return true;
    }
    if (nf == 1u) {
        uint64_t c0 = 0u;
        if (get_int_const(ctx, final_terms[0], bits, &c0)) {
            rewrite_to_const_int(ctx, ins, c0, ty);
        } else if (final_terms[0].kind == PIR_OPER_VAL) {
            gvn_set_alias(ctx, res, final_terms[0].u.val);
        } else {
            return false;
        }
        *rewrote_out = true;
        return true;
    }

    PirOperand acc = final_terms[0];
    for (uint32_t k = 1u; k + 1u < nf; ++k) {
        PirValueId ov = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR, ty, ty, PIR_FLAG_NONE,
                                            acc, final_terms[k], sline, sloc, "bf_or");
        acc = pir_op_val(ov, ty);
    }
    ins = &ctx->fn->insts.data[iid];
    ins->op          = PIR_OP_OR;
    ins->flags       = PIR_FLAG_NONE;
    ins->operands[0] = acc;
    ins->operands[1] = final_terms[nf - 1u];
    ctx->changed     = true;
    *rewrote_out     = true;
    return false;
}

static bool gvn_same_int_op(GvnCtx *ctx, PirOperand x, PirOperand y, uint32_t bits) {
    if (x.kind == PIR_OPER_VAL && x.u.val < ctx->nvals) {
        x.u.val = resolve_alias(ctx, x.u.val);
    }
    if (y.kind == PIR_OPER_VAL && y.u.val < ctx->nvals) {
        y.u.val = resolve_alias(ctx, y.u.val);
    }
    if (pir_operand_eq_exact(x, y)) return true;
    uint64_t cx = 0u, cy = 0u;
    if (get_int_const(ctx, x, bits, &cx) && get_int_const(ctx, y, bits, &cy)) {
        uint64_t m = pir_mask_bits(bits);
        return (cx & m) == (cy & m);
    }
    return false;
}

static bool gvn_fold_arith_sr(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                              PirInstId iid, PirValueId res) {
    PirInst *ins = &ctx->fn->insts.data[iid];
    /* Vector integer identity: add/or/xor(splat(0), x) -> x, sub(x, splat(0)) -> x. */
    if (ins->ty.kind == PIR_TYPE_VECTOR && ins->operand_count == 2u &&
        !has_trap_ovf_flag(ins->flags) &&
        pir_scalar_is_int(pir_vec_elem_scalar(ins->ty.u.vec)) &&
        (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
         ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR)) {
        uint32_t ebits = pir_scalar_bits(pir_vec_elem_scalar(ins->ty.u.vec), 8u);
        for (uint32_t zside = 0u; zside < 2u; ++zside) {
            if (ins->op == PIR_OP_SUB && zside == 0u) continue;
            PirOperand zop = ins->operands[zside];
            PirOperand xop = ins->operands[1u - zside];
            if (zop.kind != PIR_OPER_VAL || zop.u.val >= ctx->nvals ||
                xop.kind != PIR_OPER_VAL || xop.u.val >= ctx->nvals) {
                continue;
            }
            PirValueId zv = resolve_alias(ctx, zop.u.val);
            PirInstId zid = ctx->fn->values.data[zv].def_inst;
            if (zid == PIR_INVALID_ID) continue;
            const PirInst *zi = &ctx->fn->insts.data[zid];
            uint64_t cz = 1u;
            if (zi->op == PIR_OP_SPLAT && zi->operand_count == 1u &&
                get_int_const(ctx, zi->operands[0], ebits, &cz) && cz == 0u) {
                gvn_alias_and_neutralize(ctx, ins, res, xop.u.val);
                return true;
            }
        }
    }
    uint32_t bits = pir_scalar_int_bits(ins->ty);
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
            gvn_set_alias(ctx, res, a.u.val);
            return true;
        }
    }

    /* Boolean implication fold: (x != 0) && (x < 0) -> (x < 0). */
    if (ins->op == PIR_OP_AND && bits == 8u &&
        a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirValueId va = resolve_alias(ctx, a.u.val);
        PirValueId vb = resolve_alias(ctx, b.u.val);
        PirInstId ida = ctx->fn->values.data[va].def_inst;
        PirInstId idb = ctx->fn->values.data[vb].def_inst;
        if (ida != PIR_INVALID_ID && idb != PIR_INVALID_ID) {
            const PirInst *ia = &ctx->fn->insts.data[ida];
            const PirInst *ib = &ctx->fn->insts.data[idb];
            for (int ord = 0; ord < 2; ++ord) {
                const PirInst *cne = (ord == 0) ? ia : ib;
                const PirInst *clt = (ord == 0) ? ib : ia;
                PirValueId vlt     = (ord == 0) ? vb : va;
                if (cne->op == PIR_OP_CMP_NE && clt->op == PIR_OP_CMP_LT_S &&
                    cne->operand_count == 2u && clt->operand_count == 2u &&
                    pir_type_eq(cne->ty, clt->ty)) {
                    uint32_t cbits = pir_scalar_int_bits(clt->ty);
                    uint64_t z0 = 1u, z1 = 1u;
                    if (cbits > 0u &&
                        get_int_const(ctx, cne->operands[1], cbits, &z0) && z0 == 0u &&
                        get_int_const(ctx, clt->operands[1], cbits, &z1) && z1 == 0u &&
                        cne->operands[0].kind == PIR_OPER_VAL &&
                        clt->operands[0].kind == PIR_OPER_VAL &&
                        resolve_alias(ctx, cne->operands[0].u.val) ==
                        resolve_alias(ctx, clt->operands[0].u.val)) {
                        gvn_alias_and_neutralize(ctx, ins, res, vlt);
                        return true;
                    }
                }
            }
        }
    }

    /* 3-bit condition-code lattice for AND/OR/XOR of same-operand integer compares,
     * plus multi-zero OR: (x != 0)|(y != 0) -> (x|y) != 0, (x == 0)&(y == 0) -> (x|y) == 0. */
    if (ctx->aggressive &&
        (ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) &&
        bits == 8u && a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirValueId cc_va = resolve_alias(ctx, a.u.val);
        PirValueId cc_vb = resolve_alias(ctx, b.u.val);
        PirInstId cc_ida = ctx->fn->values.data[cc_va].def_inst;
        PirInstId cc_idb = ctx->fn->values.data[cc_vb].def_inst;
        if (cc_ida != PIR_INVALID_ID && cc_idb != PIR_INVALID_ID) {
            const PirInst *cc_ia = &ctx->fn->insts.data[cc_ida];
            const PirInst *cc_ib = &ctx->fn->insts.data[cc_idb];
            uint32_t cc_m1 = 0u, cc_m2 = 0u, cc_cls = 0u;
            PirOperand cc_x, cc_y;
            PirType cc_ty;
            if (gvn_match_same_cmp_pair(ctx, cc_ia, cc_ib,
                                        &cc_m1, &cc_m2, &cc_cls,
                                        &cc_x, &cc_y, &cc_ty)) {
                uint32_t comb = (ins->op == PIR_OP_AND) ? (cc_m1 & cc_m2)
                              : (ins->op == PIR_OP_OR)  ? (cc_m1 | cc_m2)
                                                        : (cc_m1 ^ cc_m2);
                if (comb == 0u || comb == 7u) {
                    rewrite_to_const_int(ctx, ins, (comb == 7u) ? 1u : 0u, ins->ty);
                    return true;
                }
                if (comb == cc_m1) {
                    gvn_alias_and_neutralize(ctx, ins, res, cc_va);
                    return true;
                }
                if (comb == cc_m2) {
                    gvn_alias_and_neutralize(ctx, ins, res, cc_vb);
                    return true;
                }
                PirOpcode cc_new_op;
                if (gvn_cc_to_cmp(comb, cc_cls, &cc_new_op)) {
                    ins->op          = cc_new_op;
                    ins->ty          = cc_ty;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = cc_x;
                    ins->operands[1] = cc_y;
                    ctx->changed     = true;
                    if (ctx->use_counts) {
                        if (cc_va < ctx->nvals && ctx->use_counts[cc_va] > 0u) ctx->use_counts[cc_va]--;
                        if (cc_vb < ctx->nvals && ctx->use_counts[cc_vb] > 0u) ctx->use_counts[cc_vb]--;
                        if (cc_x.kind == PIR_OPER_VAL && cc_x.u.val < ctx->nvals) ctx->use_counts[cc_x.u.val]++;
                        if (cc_y.kind == PIR_OPER_VAL && cc_y.u.val < ctx->nvals) ctx->use_counts[cc_y.u.val]++;
                    }
                    return false;
                }
            }
            /* Multi-zero OR: OR(x != 0, y != 0) -> (x | y) != 0,
             *                AND(x == 0, y == 0) -> (x | y) == 0. */
            if ((ins->op == PIR_OP_OR || ins->op == PIR_OP_AND) &&
                cc_va != cc_vb && ctx->use_counts != NULL &&
                ctx->use_counts[cc_va] == 1u && ctx->use_counts[cc_vb] == 1u) {
                PirOpcode want_cmp = (ins->op == PIR_OP_OR) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
                if (cc_ia->op == want_cmp && cc_ib->op == want_cmp &&
                    cc_ia->operand_count == 2u && cc_ib->operand_count == 2u &&
                    pir_type_eq(cc_ia->ty, cc_ib->ty)) {
                    uint32_t mz_bits = pir_scalar_int_bits(cc_ia->ty);
                    uint32_t max_int = (ctx->target && ctx->target->caps.max_int_bits > 0u)
                                       ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
                    if (mz_bits > 0u && mz_bits <= max_int && mz_bits <= 64u) {
                        PirOperand mz_x, mz_y;
                        memset(&mz_x, 0, sizeof(mz_x));
                        memset(&mz_y, 0, sizeof(mz_y));
                        uint64_t mz_z = 1u;
                        bool ok_x = false, ok_y = false;
                        if (cc_ia->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, cc_ia->operands[1], mz_bits, &mz_z) && mz_z == 0u) {
                            mz_x = cc_ia->operands[0]; ok_x = true;
                        } else if (cc_ia->operands[1].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, cc_ia->operands[0], mz_bits, &mz_z) && mz_z == 0u) {
                            mz_x = cc_ia->operands[1]; ok_x = true;
                        }
                        if (cc_ib->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, cc_ib->operands[1], mz_bits, &mz_z) && mz_z == 0u) {
                            mz_y = cc_ib->operands[0]; ok_y = true;
                        } else if (cc_ib->operands[1].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, cc_ib->operands[0], mz_bits, &mz_z) && mz_z == 0u) {
                            mz_y = cc_ib->operands[1]; ok_y = true;
                        }
                        if (ok_x && ok_y) {
                            if (mz_x.u.val < ctx->nvals) mz_x.u.val = resolve_alias(ctx, mz_x.u.val);
                            if (mz_y.u.val < ctx->nvals) mz_y.u.val = resolve_alias(ctx, mz_y.u.val);
                            PirType mz_ty  = cc_ia->ty;
                            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                            PirValueId vor = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR,
                                                                 mz_ty, mz_ty, PIR_FLAG_NONE,
                                                                 mz_x, mz_y, sline, sloc, "mzor");
                            ins = &ctx->fn->insts.data[iid];
                            ins->op          = want_cmp;
                            ins->ty          = mz_ty;
                            ins->flags       = PIR_FLAG_NONE;
                            ins->operands[0] = pir_op_val(vor, mz_ty);
                            ins->operands[1] = make_canon_imm(0u, mz_bits, mz_ty);
                            ctx->changed     = true;
                            if (ctx->use_counts) {
                                if (cc_va < ctx->nvals && ctx->use_counts[cc_va] > 0u) ctx->use_counts[cc_va]--;
                                if (cc_vb < ctx->nvals && ctx->use_counts[cc_vb] > 0u) ctx->use_counts[cc_vb]--;
                                if (mz_x.u.val < ctx->nvals) ctx->use_counts[mz_x.u.val]++;
                                if (mz_y.u.val < ctx->nvals) ctx->use_counts[mz_y.u.val]++;
                            }
                            return false;
                        }
                    }
                }
            }
        }
    }

    /* x op 0 / 0 op x */
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) {
        if (has_b && cb == 0u && a.kind == PIR_OPER_VAL) { gvn_alias_and_neutralize(ctx, ins, res, a.u.val); return true; }
        if (has_a && ca == 0u && b.kind == PIR_OPER_VAL) { gvn_alias_and_neutralize(ctx, ins, res, b.u.val); return true; }
    }
    if (ins->op == PIR_OP_SUB || ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
        if (has_b && cb == 0u && a.kind == PIR_OPER_VAL) { gvn_alias_and_neutralize(ctx, ins, res, a.u.val); return true; }
    }
    /* Double complement identity: C - (C - x) -> x (unconditional mod 2^bits). */
    if (ins->op == PIR_OP_SUB && !has_trap_ovf_flag(ins->flags) &&
        has_a && b.kind == PIR_OPER_VAL && b.u.val < ctx->nvals) {
        PirValueId bv_s = resolve_alias(ctx, b.u.val);
        PirInstId bid_s = ctx->fn->values.data[bv_s].def_inst;
        if (bid_s != PIR_INVALID_ID) {
            const PirInst *bd_s = &ctx->fn->insts.data[bid_s];
            uint64_t c2_s = 0u;
            if (bd_s->op == PIR_OP_SUB && bd_s->operand_count == 2u &&
                pir_type_eq(bd_s->ty, ins->ty) && !has_trap_ovf_flag(bd_s->flags) &&
                get_int_const(ctx, bd_s->operands[0], bits, &c2_s) && c2_s == ca &&
                bd_s->operands[1].kind == PIR_OPER_VAL) {
                gvn_alias_and_neutralize(ctx, ins, res, bd_s->operands[1].u.val);
                return true;
            }
        }
    }
    /* Constant add/sub reassociation: (x +/- c1) +/- c2 -> x +/- (c1 +/- c2).
     * Collapses chained IV increments and mod-2^W add/sub cancellations across all widths. */
    if (ctx->aggressive && (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) &&
        (bits == 8u || bits == 16u || bits == 32u || bits == 64u) &&
        !has_trap_ovf_flag(ins->flags) &&
        ((has_b && a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) ||
         (ins->op == PIR_OP_ADD && has_a && b.kind == PIR_OPER_VAL && b.u.val < ctx->nvals))) {
        PirValueId lv = has_b ? a.u.val : b.u.val;
        uint64_t c2_raw = has_b ? cb : ca;
        bool outer_sub = (ins->op == PIR_OP_SUB);
        PirInstId lid = ctx->fn->values.data[lv].def_inst;
        if (lid != PIR_INVALID_ID) {
            const PirInst *ld = &ctx->fn->insts.data[lid];
            if ((ld->op == PIR_OP_ADD || ld->op == PIR_OP_SUB) && ld->operand_count == 2u &&
                pir_type_eq(ld->ty, ins->ty) && !has_trap_ovf_flag(ld->flags)) {
                PirOperand x_op;
                uint64_t c1_raw = 0u;
                bool inner_sub = false;
                bool ok_c1 = false;
                if (ld->operands[0].kind == PIR_OPER_VAL && ld->operands[0].u.val < ctx->nvals &&
                    get_int_const(ctx, ld->operands[1], bits, &c1_raw)) {
                    x_op = ld->operands[0];
                    inner_sub = (ld->op == PIR_OP_SUB);
                    ok_c1 = true;
                } else if (ld->op == PIR_OP_ADD && ld->operands[1].kind == PIR_OPER_VAL &&
                           ld->operands[1].u.val < ctx->nvals &&
                           get_int_const(ctx, ld->operands[0], bits, &c1_raw)) {
                    x_op = ld->operands[1];
                    inner_sub = false;
                    ok_c1 = true;
                }
                if (ok_c1) {
                    uint64_t bmask = pir_mask_bits(bits);
                    uint64_t d1 = inner_sub ? ((uint64_t)0u - c1_raw) : c1_raw;
                    uint64_t d2 = outer_sub ? ((uint64_t)0u - c2_raw) : c2_raw;
                    uint64_t comb = (d1 + d2) & bmask;
                    uint32_t new_flags = PIR_FLAG_NONE;
                    /* Preserve [unsafe_s] when both steps are [unsafe_s] in the same signed direction
                     * without overflowing signed range (e.g. (iv + 1) + 1 -> iv + 2 [unsafe_s]). */
                    if ((ins->flags & PIR_FLAG_UNSAFE_S) != 0u &&
                        (ld->flags & PIR_FLAG_UNSAFE_S) != 0u) {
                        int64_t s1 = pir_sext_bits(d1 & bmask, bits);
                        int64_t s2 = pir_sext_bits(d2 & bmask, bits);
                        int64_t smax = gvn_smax(bits);
                        int64_t smin = gvn_smin(bits);
                        if (s1 > smin && s2 > smin &&
                            ((s1 > 0 && s2 > 0 && s1 <= smax - s2) ||
                             (s1 < 0 && s2 < 0 && s1 >= smin - s2))) {
                            new_flags = PIR_FLAG_UNSAFE_S;
                        }
                    }
                    x_op.u.val = resolve_alias(ctx, x_op.u.val);
                    if (comb == 0u) {
                        gvn_alias_and_neutralize(ctx, ins, res, x_op.u.val);
                        return true;
                    }
                    int64_t scomb = pir_sext_bits(comb, bits);
                    if (scomb < 0 && scomb > gvn_smin(bits)) {
                        ins->op          = PIR_OP_SUB;
                        ins->flags       = new_flags;
                        ins->operands[0] = x_op;
                        ins->operands[1] = pir_op_imm_i((uint64_t)(-scomb) & bmask, false, ins->ty);
                    } else {
                        ins->op          = PIR_OP_ADD;
                        ins->flags       = new_flags;
                        ins->operands[0] = x_op;
                        ins->operands[1] = pir_op_imm_i(comb, false, ins->ty);
                    }
                    return false;
                }
            }
        }
    }
    /* Reuse-gated stencil scaling: shl.i32/i64(add/sub(x, k), s) -> add/sub(existing_shl, k<<s)
     * when shl(x, s) [mask] is already in GVN. */
    if (ctx->aggressive && ins->op == PIR_OP_SHL && (bits == 64u || bits == 32u) && has_b &&
        cb >= 1u && cb <= 3u && a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
        PirInstId aid = ctx->fn->values.data[a.u.val].def_inst;
        if (aid != PIR_INVALID_ID) {
            const PirInst *ad = &ctx->fn->insts.data[aid];
            if ((ad->op == PIR_OP_ADD || ad->op == PIR_OP_SUB) && ad->operand_count == 2u &&
                pir_type_eq(ad->ty, ins->ty) &&
                (ad->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                PirOperand x_op;
                int64_t delta = 0;
                bool ok_k = false;
                uint64_t kc = 0u;
                if (ad->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ad->operands[1], bits, &kc)) {
                    x_op = ad->operands[0];
                    delta = pir_sext_bits(kc, bits);
                    if (ad->op == PIR_OP_SUB) {
                        if (delta == INT64_MIN) ok_k = false;
                        else { delta = -delta; ok_k = true; }
                    } else {
                        ok_k = true;
                    }
                } else if (ad->op == PIR_OP_ADD && ad->operands[1].kind == PIR_OPER_VAL &&
                           get_int_const(ctx, ad->operands[0], bits, &kc)) {
                    x_op = ad->operands[1];
                    delta = pir_sext_bits(kc, bits);
                    ok_k = true;
                }
                if (ok_k && delta >= -65536 && delta <= 65536) {
                    x_op.u.val = resolve_alias(ctx, x_op.u.val);
                    PirOperand pops[2] = { x_op, pir_op_imm_i(cb, false, ins->ty) };
                    PirInst probe = pir_make_inst(PIR_OP_SHL, ins->ty, 0u, 0u);
                    probe.flags = PIR_FLAG_NONE;
                    probe.operand_count = 2u;
                    PirValueId sh_v = gvn_lookup_expr(ctx, &probe, pops);
                    if (sh_v != PIR_INVALID_ID) {
                        int64_t scaled = delta * (INT64_C(1) << cb);
                        ins->op          = (scaled < 0) ? PIR_OP_SUB : PIR_OP_ADD;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(sh_v, ins->ty);
                        ins->operands[1] = pir_op_imm_i((uint64_t)(scaled < 0 ? -scaled : scaled),
                                                        false, ins->ty);
                        return false;
                    }
                }
            }
        }
    }
    if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
        (ins->flags & PIR_FLAG_TRAP) == 0u) {
        uint64_t bmask = pir_mask_bits(bits);
        if (has_a && (ca & bmask) == 0u) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_SAR && has_a && (ca & bmask) == bmask) {
            rewrite_to_const_int(ctx, ins, bmask, ins->ty);
            return true;
        }
        if (has_b && (cb & (uint64_t)(bits - 1u)) == 0u && a.kind == PIR_OPER_VAL) {
            gvn_alias_and_neutralize(ctx, ins, res, a.u.val);
            return true;
        }
        /* Combine consecutive same-direction constant shifts:
         * shl(shl(x, c1), c2) -> shl(x, c1 + c2) (or 0 if >= bits),
         * shr(shr(x, c1), c2) -> shr(x, c1 + c2) (or 0 if >= bits),
         * sar(sar(x, c1), c2) -> sar(x, min(c1 + c2, bits - 1)). */
        if (has_b && ((ins->flags & PIR_FLAG_UNSAFE) == 0u || cb < (uint64_t)bits) &&
            a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
            uint64_t sh2 = cb & (uint64_t)(bits - 1u);
            PirInstId did = ctx->fn->values.data[a.u.val].def_inst;
            if (did != PIR_INVALID_ID) {
                const PirInst *d = &ctx->fn->insts.data[did];
                uint64_t c1 = 0u;
                if (d->op == ins->op && d->operand_count == 2u &&
                    (d->flags & PIR_FLAG_TRAP) == 0u &&
                    pir_type_eq(d->ty, ins->ty) &&
                    get_int_const(ctx, d->operands[1], bits, &c1) &&
                    ((d->flags & PIR_FLAG_UNSAFE) == 0u || c1 < (uint64_t)bits)) {
                    uint64_t sh1 = c1 & (uint64_t)(bits - 1u);
                    uint64_t tot = sh1 + sh2;
                    if (tot < (uint64_t)bits) {
                        PirOperand xop = d->operands[0];
                        if (xop.kind == PIR_OPER_VAL && xop.u.val < ctx->nvals) {
                            xop.u.val = resolve_alias(ctx, xop.u.val);
                        }
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = xop;
                        ins->operands[1] = pir_op_imm_i(tot, false, ins->ty);
                        return false;
                    } else if (ins->op != PIR_OP_SAR) {
                        rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                        return true;
                    } else {
                        PirOperand xop = d->operands[0];
                        if (xop.kind == PIR_OPER_VAL && xop.u.val < ctx->nvals) {
                            xop.u.val = resolve_alias(ctx, xop.u.val);
                        }
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = xop;
                        ins->operands[1] = pir_op_imm_i((uint64_t)(bits - 1u), false, ins->ty);
                        return false;
                    }
                } else if (ins->op == PIR_OP_SHR && d->op == PIR_OP_SHL &&
                           d->operand_count == 2u &&
                           (d->flags & PIR_FLAG_TRAP) == 0u &&
                           pir_type_eq(d->ty, ins->ty) &&
                           get_int_const(ctx, d->operands[1], bits, &c1) &&
                           ((d->flags & PIR_FLAG_UNSAFE) == 0u || c1 < (uint64_t)bits)) {
                    uint64_t sh1 = c1 & (uint64_t)(bits - 1u);
                    if (sh1 == sh2 && sh1 > 0u && sh1 < (uint64_t)bits) {
                        uint64_t mask = (UINT64_C(1) << (bits - (uint32_t)sh1)) - UINT64_C(1);
                        PirOperand xop = d->operands[0];
                        if (xop.kind == PIR_OPER_VAL && xop.u.val < ctx->nvals) {
                            xop.u.val = resolve_alias(ctx, xop.u.val);
                        }
                        xop.type         = ins->ty;
                        ins->op          = PIR_OP_AND;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = xop;
                        ins->operands[1] = pir_op_imm_i(mask, false, ins->ty);
                        ctx->changed     = true;
                        return false;
                    }
                }
            }
        }
        /* Open-coded 32x32->64 mulhi recognition:
         *   sar.i64(mul.i64(sext.i64(x32), sext.i64(y32)), 32) -> sext.i64(mul_wide_s.i32(x32, y32).hi)
         *   shr.i64(mul.i64(zext.i64(x32), zext.i64(y32)), 32) -> zext.i64(mul_wide_u.i32(x32, y32).hi) */
        if (ctx->aggressive && (ins->op == PIR_OP_SAR || ins->op == PIR_OP_SHR) &&
            bits == 64u && has_b && (cb & 63u) == 32u &&
            ((ins->flags & PIR_FLAG_UNSAFE) == 0u || cb == 32u) &&
            a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals &&
            ctx->target && ctx->target->caps.has_mul_wide &&
            (ctx->target->caps.max_int_bits == 0u || ctx->target->caps.max_int_bits >= 32u)) {
            PirValueId mh_mv = resolve_alias(ctx, a.u.val);
            bool mh_use_ok = (ctx->target->ptr_bytes == 4u) ||
                             (ctx->use_counts != NULL && mh_mv < ctx->nvals &&
                              ctx->use_counts[mh_mv] == 1u);
            if (mh_use_ok) {
                PirInstId mh_did = ctx->fn->values.data[mh_mv].def_inst;
                if (mh_did != PIR_INVALID_ID) {
                    const PirInst *mh_md = &ctx->fn->insts.data[mh_did];
                    if (mh_md->op == PIR_OP_MUL && mh_md->operand_count == 2u &&
                        pir_type_eq(mh_md->ty, ins->ty) &&
                        !has_trap_ovf_flag(mh_md->flags) &&
                        (mh_md->flags & PIR_FLAG_TRAP) == 0u) {
                        PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
                        bool orig_sar  = (ins->op == PIR_OP_SAR);
                        for (int pass = 0; pass < (orig_sar ? 1 : 2); ++pass) {
                            bool want_sext = orig_sar ? true : (pass == 1);
                            PirOpcode ext_op = want_sext ? PIR_OP_SEXT : PIR_OP_ZEXT;
                            PirOperand ops32[2];
                            bool is_c32[2] = { false, false };
                            uint64_t c32_v[2] = { 0u, 0u };
                            bool both_ok = true;
                            for (int oi = 0; oi < 2; ++oi) {
                                PirOperand mop = mh_md->operands[oi];
                                uint64_t c64 = 0u;
                                if (get_int_const(ctx, mop, 64u, &c64)) {
                                    if (want_sext) {
                                        int64_t cs = (int64_t)c64;
                                        if (cs < INT32_MIN || cs > INT32_MAX) { both_ok = false; break; }
                                        is_c32[oi] = true;
                                        c32_v[oi]  = (uint64_t)(uint32_t)(int32_t)cs;
                                    } else {
                                        if (c64 > UINT32_MAX) { both_ok = false; break; }
                                        is_c32[oi] = true;
                                        c32_v[oi]  = c64;
                                    }
                                    continue;
                                }
                                if (mop.kind != PIR_OPER_VAL || mop.u.val >= ctx->nvals) {
                                    both_ok = false;
                                    break;
                                }
                                PirValueId ev = resolve_alias(ctx, mop.u.val);
                                PirInstId edid = ctx->fn->values.data[ev].def_inst;
                                if (edid == PIR_INVALID_ID) { both_ok = false; break; }
                                const PirInst *ed = &ctx->fn->insts.data[edid];
                                if (ed->op != ext_op || ed->operand_count != 1u ||
                                    ed->operands[0].kind != PIR_OPER_VAL ||
                                    !pir_type_eq(ed->operands[0].type, i32_ty)) {
                                    both_ok = false;
                                    break;
                                }
                                PirValueId xv = resolve_alias(ctx, ed->operands[0].u.val);
                                ops32[oi] = pir_op_val(xv, i32_ty);
                            }
                            if (both_ok && !(is_c32[0] && is_c32[1])) {
                                uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                                for (int oi = 0; oi < 2; ++oi) {
                                    if (is_c32[oi]) {
                                        PirValueId cv = gvn_emit_const_before(ctx, blk_id, j_io, i32_ty,
                                                                              c32_v[oi], sline, sloc, "mwc");
                                        ops32[oi] = pir_op_val(cv, i32_ty);
                                    }
                                }
                                PirValueId vhi = gvn_emit_mul_wide_hi(
                                    ctx, blk_id, j_io,
                                    want_sext ? PIR_OP_MUL_WIDE_S : PIR_OP_MUL_WIDE_U,
                                    i32_ty, ops32[0], ops32[1], sline, sloc);
                                ins = &ctx->fn->insts.data[iid];
                                ins->op            = orig_sar ? PIR_OP_SEXT : PIR_OP_ZEXT;
                                ins->flags         = PIR_FLAG_NONE;
                                ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                                ins->operands[0]   = pir_op_val(vhi, i32_ty);
                                ins->operand_count = 1u;
                                ctx->changed       = true;
                                if (ctx->use_counts) {
                                    if (mh_mv < ctx->nvals && ctx->use_counts[mh_mv] > 0u) {
                                        ctx->use_counts[mh_mv]--;
                                    }
                                    for (int oi = 0; oi < 2; ++oi) {
                                        if (ops32[oi].kind == PIR_OPER_VAL && ops32[oi].u.val < ctx->nvals) {
                                            ctx->use_counts[ops32[oi].u.val]++;
                                        }
                                    }
                                }
                                return false;
                            }
                        }
                    }
                }
            }
        }
        if (ctx->lower_divrem && !has_b && b.kind == PIR_OPER_VAL &&
            (ins->flags & PIR_FLAG_UNSAFE) == 0u) {
            int64_t slo = 0, shi = 0;
            if (gvn_get_srange(ctx, b, bits, &slo, &shi) &&
                slo >= 0 && shi < (int64_t)bits) {
                ins->flags |= PIR_FLAG_UNSAFE;
            }
        }
    }
    if (ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR) {
        if (has_b && (cb & (uint64_t)(bits - 1u)) == 0u && a.kind == PIR_OPER_VAL) {
            gvn_set_alias(ctx, res, a.u.val);
            return true;
        }
    }
    /* Rotate idiom recognition: (x >> c1) | (x << c2) (or ^ / wrap +) -> rotr(x, c1)
     * when c1 + c2 == bits (32 or 64) and target supports native hardware rotate
     * (or pre-i64-legalization on 32-bit targets, where wide_int lowers rotr.i64 directly). */
    if ((ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
         (ins->op == PIR_OP_ADD && !has_trap_ovf_flag(ins->flags))) &&
        ctx->target &&
        (ctx->target->caps.has_hw_rot ||
         (bits == 64u && ctx->target->ptr_bytes == 4u)) &&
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
                /* Variable rotate recognition (OR only, non-trapping shifts):
                 * Under PIR's default mod-width shift semantics, (x << k) | (x >> (W - k))
                 * equals rotl(x, k) for ALL k (including k % W == 0, where x | x == x).
                 * XOR and ADD are excluded because they do not preserve x when k % W == 0. */
                if (x0 == x1 && ins->op == PIR_OP_OR &&
                    (d_shr->flags & PIR_FLAG_TRAP) == 0u &&
                    (d_shl->flags & PIR_FLAG_TRAP) == 0u) {
                    PirOperand k_shl = gvn_strip_rot_mask(ctx, d_shl->operands[1], bits);
                    PirOperand k_shr = gvn_strip_rot_mask(ctx, d_shr->operands[1], bits);
                    PirOpcode rot_op = PIR_OP_OR;
                    bool matched_rot = false;
                    PirOperand rot_k;
                    memset(&rot_k, 0, sizeof(rot_k));
                    if (k_shl.kind == PIR_OPER_VAL &&
                        gvn_is_rot_complement(ctx, d_shr->operands[1], k_shl, bits)) {
                        rot_op = PIR_OP_ROTL;
                        rot_k  = k_shl;
                        matched_rot = true;
                    } else if (k_shr.kind == PIR_OPER_VAL &&
                               gvn_is_rot_complement(ctx, d_shl->operands[1], k_shr, bits)) {
                        rot_op = PIR_OP_ROTR;
                        rot_k  = k_shr;
                        matched_rot = true;
                    }
                    if (matched_rot) {
                        PirOperand xop = d_shr->operands[0];
                        xop.u.val = x0;
                        xop.type  = ins->ty;
                        rot_k.type = ins->ty;
                        ins->op          = rot_op;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = xop;
                        ins->operands[1] = rot_k;
                        return false;
                    }
                }
            }
        }
    }
    /* Bitwise-select algebraic identity:
     *   (b & c) | ((~b) & d)  (or ^, any operand commutation) -> ((c ^ d) & b) ^ d
     * Saves 1 NOT + 1 register copy when the inner ops are single-use. */
    if (ctx->aggressive && (ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) &&
        ctx->use_counts != NULL &&
        a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirValueId va = resolve_alias(ctx, a.u.val);
        PirValueId vb = resolve_alias(ctx, b.u.val);
        if (va != vb && ctx->use_counts[va] == 1u && ctx->use_counts[vb] == 1u) {
            PirInstId da_id = ctx->fn->values.data[va].def_inst;
            PirInstId db_id = ctx->fn->values.data[vb].def_inst;
            if (da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
                const PirInst *da = &ctx->fn->insts.data[da_id];
                const PirInst *db = &ctx->fn->insts.data[db_id];
                if (da->op == PIR_OP_AND && db->op == PIR_OP_AND &&
                    da->operand_count == 2u && db->operand_count == 2u &&
                    pir_type_eq(da->ty, ins->ty) && pir_type_eq(db->ty, ins->ty)) {
                    uint64_t all_ones = pir_mask_bits(bits);
                    bool matched_bsel = false;
                    PirOperand op_b = {0}, op_c = {0}, op_d = {0};
                    PirValueId not_v = PIR_INVALID_ID;
                    for (int side = 0; side < 2 && !matched_bsel; ++side) {
                        const PirInst *and_not = (side == 0) ? db : da;
                        const PirInst *and_pos = (side == 0) ? da : db;
                        for (int ni = 0; ni < 2 && !matched_bsel; ++ni) {
                            PirOperand cand_not = and_not->operands[ni];
                            if (cand_not.kind != PIR_OPER_VAL || cand_not.u.val >= ctx->nvals) {
                                continue;
                            }
                            PirValueId nv = resolve_alias(ctx, cand_not.u.val);
                            if (ctx->use_counts[nv] != 1u) continue;
                            PirInstId ndid = ctx->fn->values.data[nv].def_inst;
                            if (ndid == PIR_INVALID_ID) continue;
                            const PirInst *nd = &ctx->fn->insts.data[ndid];
                            PirOperand inner_b = {0};
                            bool is_not = false;
                            if (nd->op == PIR_OP_NOT && nd->operand_count == 1u &&
                                pir_type_eq(nd->ty, ins->ty)) {
                                inner_b = nd->operands[0];
                                is_not = true;
                            } else if (nd->op == PIR_OP_XOR && nd->operand_count == 2u &&
                                       pir_type_eq(nd->ty, ins->ty)) {
                                uint64_t xc = 0u;
                                if (get_int_const(ctx, nd->operands[1], bits, &xc) &&
                                    xc == all_ones) {
                                    inner_b = nd->operands[0];
                                    is_not = true;
                                } else if (get_int_const(ctx, nd->operands[0], bits, &xc) &&
                                           xc == all_ones) {
                                    inner_b = nd->operands[1];
                                    is_not = true;
                                }
                            }
                            if (!is_not || inner_b.kind != PIR_OPER_VAL ||
                                inner_b.u.val >= ctx->nvals) {
                                continue;
                            }
                            PirValueId bv = resolve_alias(ctx, inner_b.u.val);
                            for (int pi = 0; pi < 2; ++pi) {
                                PirOperand cand_b = and_pos->operands[pi];
                                if (cand_b.kind == PIR_OPER_VAL && cand_b.u.val < ctx->nvals &&
                                    resolve_alias(ctx, cand_b.u.val) == bv) {
                                    op_b = pir_op_val(bv, ins->ty);
                                    op_c = and_pos->operands[1 - pi];
                                    op_d = and_not->operands[1 - ni];
                                    if (op_c.kind == PIR_OPER_VAL && op_c.u.val < ctx->nvals) {
                                        op_c.u.val = resolve_alias(ctx, op_c.u.val);
                                    }
                                    if (op_d.kind == PIR_OPER_VAL && op_d.u.val < ctx->nvals) {
                                        op_d.u.val = resolve_alias(ctx, op_d.u.val);
                                    }
                                    not_v = nv;
                                    matched_bsel = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (matched_bsel) {
                        PirType ty = ins->ty;
                        uint32_t sline = ins->src_line;
                        uint32_t sloc  = ins->loc_idx;
                        PirValueId xcd = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_XOR,
                                                             ty, ty, PIR_FLAG_NONE,
                                                             op_c, op_d, sline, sloc, "bsel_x");
                        PirValueId ab  = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND,
                                                             ty, ty, PIR_FLAG_NONE,
                                                             pir_op_val(xcd, ty), op_b,
                                                             sline, sloc, "bsel_a");
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = PIR_OP_XOR;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(ab, ty);
                        ins->operands[1] = op_d;
                        if (ctx->use_counts) {
                            if (va < ctx->nvals && ctx->use_counts[va] > 0u) ctx->use_counts[va]--;
                            if (vb < ctx->nvals && ctx->use_counts[vb] > 0u) ctx->use_counts[vb]--;
                            if (not_v < ctx->nvals && ctx->use_counts[not_v] > 0u) ctx->use_counts[not_v]--;
                        }
                        return false;
                    }
                }
            }
        }
    }
    /* Bitwise identity:
     *   (x & y) ^ (x | y) -> x ^ y   (commutative in ^, &, |)
     *   (x | y) - (x & y) -> x ^ y   (non-trapping; (x|y) >= (x&y) bit-by-bit, no borrow) */
    if ((ins->op == PIR_OP_XOR || (ins->op == PIR_OP_SUB && !has_trap_ovf_flag(ins->flags))) &&
        a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirValueId va = resolve_alias(ctx, a.u.val);
        PirValueId vb = resolve_alias(ctx, b.u.val);
        PirInstId da_id = ctx->fn->values.data[va].def_inst;
        PirInstId db_id = ctx->fn->values.data[vb].def_inst;
        if (da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
            const PirInst *da = &ctx->fn->insts.data[da_id];
            const PirInst *db = &ctx->fn->insts.data[db_id];
            bool op_pair_ok = (ins->op == PIR_OP_XOR)
                              ? ((da->op == PIR_OP_AND && db->op == PIR_OP_OR) ||
                                 (da->op == PIR_OP_OR  && db->op == PIR_OP_AND))
                              : (da->op == PIR_OP_OR && db->op == PIR_OP_AND);
            if (op_pair_ok && da->operand_count == 2u && db->operand_count == 2u &&
                pir_type_eq(da->ty, ins->ty) && pir_type_eq(db->ty, ins->ty)) {
                PirOperand a0 = da->operands[0];
                PirOperand a1 = da->operands[1];
                PirOperand b0 = db->operands[0];
                PirOperand b1 = db->operands[1];
                if (a0.kind == PIR_OPER_VAL && a0.u.val < ctx->nvals) {
                    a0.u.val = resolve_alias(ctx, a0.u.val);
                }
                if (a1.kind == PIR_OPER_VAL && a1.u.val < ctx->nvals) {
                    a1.u.val = resolve_alias(ctx, a1.u.val);
                }
                if ((gvn_same_int_op(ctx, a0, b0, bits) && gvn_same_int_op(ctx, a1, b1, bits)) ||
                    (gvn_same_int_op(ctx, a0, b1, bits) && gvn_same_int_op(ctx, a1, b0, bits))) {
                    if (gvn_same_int_op(ctx, a0, a1, bits)) {
                        rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                        return true;
                    }
                    ins->op          = PIR_OP_XOR;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = a0;
                    ins->operands[1] = a1;
                    ctx->changed     = true;
                    if (ctx->use_counts) {
                        if (va < ctx->nvals && ctx->use_counts[va] > 0u) ctx->use_counts[va]--;
                        if (vb < ctx->nvals && ctx->use_counts[vb] > 0u) ctx->use_counts[vb]--;
                        if (a0.kind == PIR_OPER_VAL && a0.u.val < ctx->nvals) ctx->use_counts[a0.u.val]++;
                        if (a1.kind == PIR_OPER_VAL && a1.u.val < ctx->nvals) ctx->use_counts[a1.u.val]++;
                    }
                    return false;
                }
            }
        }
    }
    if (ins->op == PIR_OP_OR) {
        if (ctx->aggressive && gvn_fold_range_logic(ctx, blk_id, j_io, iid, a, b, true)) {
            return false;
        }
        bool bf_rewrote = false;
        if (gvn_try_combine_bitfield_or(ctx, blk_id, j_io, iid, res, bits, &bf_rewrote)) {
            return true;
        }
        if (bf_rewrote) return false;
        if (gvn_try_fold_disjoint_bitfield_chain(ctx, blk_id, j_io, iid, res, bits, &bf_rewrote)) {
            return true;
        }
        if (bf_rewrote) return false;
    }
    if (ins->op == PIR_OP_AND) {
        if ((has_b && cb == 0u) || (has_a && ca == 0u)) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        if (ctx->aggressive && gvn_fold_range_logic(ctx, blk_id, j_io, iid, a, b, false)) {
            return false;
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
            uint64_t tmask = pir_mask_bits(bits);
            uint64_t mm_u = mval & tmask;
            /* Modular-mask / irrelevant-term / nested-mask stripping:
             *   (x & M1) & M2 -> x & (M1 & M2)
             *   (x | y)  & M  -> x & M  whenever all nonzero bits of y are outside M
             *   (x ^ y)  & M  -> x & M  whenever all nonzero bits of y are outside M
             *   (x + C)  & M  -> x & M  whenever (C & low_bits_up_to_msb(M)) == 0 (non-trapping)
             *   (x - C)  & M  -> x & M  whenever (C & low_bits_up_to_msb(M)) == 0 (non-trapping) */
            if (mm_u != 0u && mm_u != tmask) {
                PirValueId orig_v = resolve_alias(ctx, vop.u.val);
                PirOperand cur_vop = vop;
                cur_vop.u.val = orig_v;
                uint64_t cur_mask = mm_u;
                bool unwrapped_c = false;
                for (int step = 0; step < 8 && cur_mask != 0u; ++step) {
                    if (cur_vop.kind != PIR_OPER_VAL || cur_vop.u.val >= ctx->nvals) break;
                    PirValueId cv = resolve_alias(ctx, cur_vop.u.val);
                    PirInstId cdid = ctx->fn->values.data[cv].def_inst;
                    if (cdid == PIR_INVALID_ID) break;
                    const PirInst *cdi = &ctx->fn->insts.data[cdid];
                    if (cdi->operand_count != 2u || !pir_type_eq(cdi->ty, ins->ty)) break;

                    if (cdi->op == PIR_OP_AND) {
                        uint64_t kc = 0u;
                        PirOperand next_x;
                        memset(&next_x, 0, sizeof(next_x));
                        bool ok_and = false;
                        if (cdi->operands[0].kind == PIR_OPER_VAL && cdi->operands[0].u.val < ctx->nvals &&
                            get_int_const(ctx, cdi->operands[1], bits, &kc)) {
                            next_x = cdi->operands[0];
                            ok_and = true;
                        } else if (cdi->operands[1].kind == PIR_OPER_VAL && cdi->operands[1].u.val < ctx->nvals &&
                                   get_int_const(ctx, cdi->operands[0], bits, &kc)) {
                            next_x = cdi->operands[1];
                            ok_and = true;
                        }
                        if (!ok_and) break;
                        uint64_t comb = cur_mask & (kc & tmask);
                        bool multi_use = (ctx->use_counts && cv < ctx->nvals && ctx->use_counts[cv] > 1u);
                        if (multi_use && comb != 0u && comb != cur_mask && comb != (kc & tmask) &&
                            !fits_target_imm_for_op(ctx->target, PIR_OP_AND, comb, bits) &&
                            fits_target_imm_for_op(ctx->target, PIR_OP_AND, cur_mask, bits)) {
                            break;
                        }
                        next_x.u.val = resolve_alias(ctx, next_x.u.val);
                        cur_vop = next_x;
                        cur_mask = comb;
                        unwrapped_c = true;
                        continue;
                    }

                    if (cdi->op == PIR_OP_OR || cdi->op == PIR_OP_XOR) {
                        PirOperand next_x;
                        memset(&next_x, 0, sizeof(next_x));
                        bool ok_bit = false;
                        uint64_t nz1 = (~gvn_known_zero_bits_op(ctx, cdi->operands[1], bits, 0)) & tmask;
                        if (cdi->operands[0].kind == PIR_OPER_VAL && cdi->operands[0].u.val < ctx->nvals &&
                            (nz1 & cur_mask) == 0u) {
                            next_x = cdi->operands[0];
                            ok_bit = true;
                        } else {
                            uint64_t nz0 = (~gvn_known_zero_bits_op(ctx, cdi->operands[0], bits, 0)) & tmask;
                            if (cdi->operands[1].kind == PIR_OPER_VAL && cdi->operands[1].u.val < ctx->nvals &&
                                (nz0 & cur_mask) == 0u) {
                                next_x = cdi->operands[1];
                                ok_bit = true;
                            }
                        }
                        if (!ok_bit) break;
                        next_x.u.val = resolve_alias(ctx, next_x.u.val);
                        cur_vop = next_x;
                        unwrapped_c = true;
                        continue;
                    }

                    if ((cdi->op == PIR_OP_ADD || cdi->op == PIR_OP_SUB) &&
                        (cdi->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                        uint64_t low_msb = cur_mask;
                        low_msb |= low_msb >> 1u;
                        low_msb |= low_msb >> 2u;
                        low_msb |= low_msb >> 4u;
                        low_msb |= low_msb >> 8u;
                        low_msb |= low_msb >> 16u;
                        low_msb |= low_msb >> 32u;
                        low_msb &= tmask;
                        uint64_t kc = 0u;
                        PirOperand next_x;
                        memset(&next_x, 0, sizeof(next_x));
                        bool ok_step = false;
                        if (cdi->operands[0].kind == PIR_OPER_VAL && cdi->operands[0].u.val < ctx->nvals &&
                            get_int_const(ctx, cdi->operands[1], bits, &kc) &&
                            ((kc & tmask) & low_msb) == 0u) {
                            next_x = cdi->operands[0];
                            ok_step = true;
                        } else if (cdi->op == PIR_OP_ADD &&
                                   cdi->operands[1].kind == PIR_OPER_VAL && cdi->operands[1].u.val < ctx->nvals &&
                                   get_int_const(ctx, cdi->operands[0], bits, &kc) &&
                                   ((kc & tmask) & low_msb) == 0u) {
                            next_x = cdi->operands[1];
                            ok_step = true;
                        }
                        if (!ok_step) break;
                        next_x.u.val = resolve_alias(ctx, next_x.u.val);
                        cur_vop = next_x;
                        unwrapped_c = true;
                        continue;
                    }
                    break;
                }
                if (unwrapped_c) {
                    if (cur_mask == 0u) {
                        rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                        return true;
                    }
                    vop = cur_vop;
                    mval = cur_mask;
                    mm_u = cur_mask;
                    ins->operands[0] = vop;
                    ins->operands[1] = pir_op_imm_i(cur_mask, false, ins->ty);
                    ctx->changed = true;
                    if (ctx->use_counts && vop.u.val != orig_v) {
                        if (orig_v < ctx->nvals && ctx->use_counts[orig_v] > 0u) {
                            ctx->use_counts[orig_v]--;
                        }
                        if (vop.u.val < ctx->nvals) {
                            ctx->use_counts[vop.u.val]++;
                        }
                    }
                }
            }
            uint64_t kz = gvn_known_zero_bits_op(ctx, vop, bits, 0);
            if (((~mval) & tmask & (~kz)) == 0u) {
                gvn_set_alias(ctx, res, vop.u.val);
                return true;
            }
            if ((mval & tmask & (~kz)) == 0u) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
            /* Mod-2^K ring cancellation under low-byte/halfword/word masks
             * (e.g. and.i32(sub(and(add(x, 1), 255), 1), 255) -> and.i32(x, 255) / zext). */
            uint32_t low_bits = 0u;
            uint64_t mm = mval & tmask;
            if (mm == UINT64_C(0xFF) && bits > 8u)            low_bits = 8u;
            else if (mm == UINT64_C(0xFFFF) && bits > 16u)    low_bits = 16u;
            else if (mm == UINT64_C(0xFFFFFFFF) && bits > 32u) low_bits = 32u;
            if (low_bits > 0u) {
                PirOperand base_op;
                uint64_t delta = 0u;
                bool saw_addsub = false;
                if (gvn_unwrap_low_bits_addsub(ctx, vop, low_bits,
                                               &base_op, &delta, &saw_addsub) &&
                    saw_addsub && delta == 0u) {
                    if (pir_type_eq(base_op.type, ins->ty)) {
                        ins->operands[0] = base_op;
                        ins->operands[1] = pir_op_imm_i(mm, false, ins->ty);
                        return false;
                    }
                    if (pir_scalar_int_bits(base_op.type) == low_bits) {
                        ins->op            = PIR_OP_ZEXT;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                        ins->operands[0]   = base_op;
                        ins->operand_count = 1u;
                        return false;
                    }
                }
            }
            /* Cross-width low-mask CSE (e.g. Duktape dispatch: and.i64(zext.i64(x32), 0xff)
             * paired with and.i32(x32, 0xff) / zext.i32(trunc.i8(x32))). */
            if (bits == 32u) {
                PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
                PirOperand zops[1] = { vop };
                PirInst zprobe = pir_make_inst(PIR_OP_ZEXT, i64_ty, 0u, 0u);
                zprobe.operand_count = 1u;
                PirValueId zx = gvn_lookup_expr(ctx, &zprobe, zops);
                if (zx != PIR_INVALID_ID) {
                    PirOperand aops[2] = {
                        pir_op_val(zx, i64_ty),
                        pir_op_imm_i(mval & tmask, false, i64_ty)
                    };
                    PirInst aprobe = pir_make_inst(PIR_OP_AND, i64_ty, 0u, 0u);
                    aprobe.operand_count = 2u;
                    PirValueId existing = gvn_lookup_expr(ctx, &aprobe, aops);
                    if (existing != PIR_INVALID_ID) {
                        ins->op            = PIR_OP_TRUNC;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                        ins->operands[0]   = pir_op_val(existing, i64_ty);
                        ins->operand_count = 1u;
                        return false;
                    }
                }
            } else if (bits == 64u && (mval & tmask) <= UINT64_C(0xFFFFFFFF)) {
                PirInstId zdid = ctx->fn->values.data[vop.u.val].def_inst;
                if (zdid != PIR_INVALID_ID) {
                    const PirInst *zdi = &ctx->fn->insts.data[zdid];
                    if (zdi->op == PIR_OP_ZEXT && zdi->operand_count == 1u &&
                        zdi->operands[0].kind == PIR_OPER_VAL &&
                        zdi->operands[0].type.kind == PIR_TYPE_SCALAR &&
                        zdi->operands[0].type.u.scalar == PIR_SCALAR_I32) {
                        PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
                        PirValueId yv = resolve_alias(ctx, zdi->operands[0].u.val);
                        PirOperand aops[2] = {
                            pir_op_val(yv, i32_ty),
                            pir_op_imm_i(mval & UINT64_C(0xFFFFFFFF), false, i32_ty)
                        };
                        PirInst aprobe = pir_make_inst(PIR_OP_AND, i32_ty, 0u, 0u);
                        aprobe.operand_count = 2u;
                        PirValueId existing = gvn_lookup_expr(ctx, &aprobe, aops);
                        if (existing != PIR_INVALID_ID) {
                            ins->op            = PIR_OP_ZEXT;
                            ins->flags         = PIR_FLAG_NONE;
                            ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                            ins->operands[0]   = pir_op_val(existing, i32_ty);
                            ins->operand_count = 1u;
                            return false;
                        }
                    }
                }
            }
            /* Demanded-bits inner-mask stripping:
             * and(xor/or/add/sub(and(z, M2) or zext(trunc(z)), y), mval) -> strip inner mask
             * when mval is a subset of M2 (and contiguous low bits for add/sub) and inner op
             * is single-use and non-trapping. */
            PirInstId did = ctx->fn->values.data[vop.u.val].def_inst;
            if (did != PIR_INVALID_ID && (mval & tmask) != 0u) {
                PirInst *di = &ctx->fn->insts.data[did];
                bool is_bitwise = (di->op == PIR_OP_XOR || di->op == PIR_OP_OR);
                bool is_low_mask = ((mval & tmask) > 0u) && (((mval & tmask) & ((mval & tmask) + 1u)) == 0u);
                bool is_addsub = (di->op == PIR_OP_ADD || di->op == PIR_OP_SUB) &&
                                 is_low_mask && (di->flags == PIR_FLAG_NONE);
                if ((is_bitwise || is_addsub) && di->operand_count == 2u &&
                    pir_type_eq(di->ty, ins->ty) &&
                    ctx->use_counts && ctx->use_counts[vop.u.val] == 1u) {
                    PirInst old_di = *di;
                    PirOperand old_ops[2] = { di->operands[0], di->operands[1] };
                    bool s0 = gvn_strip_inner_mask(ctx, &di->operands[0], mval & tmask, bits);
                    bool s1 = gvn_strip_inner_mask(ctx, &di->operands[1], mval & tmask, bits);
                    if (s0 || s1) {
                        gvn_invalidate_val_entry(ctx, &old_di, old_ops, vop.u.val);
                        ctx->changed = true;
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
        if (has_b && cb == 1u && a.kind == PIR_OPER_VAL) { gvn_alias_and_neutralize(ctx, ins, res, a.u.val); return true; }
        if (has_a && ca == 1u && b.kind == PIR_OPER_VAL) { gvn_alias_and_neutralize(ctx, ins, res, b.u.val); return true; }

        /* Strength reduction: mul x, 2^k -> shl x, k [mask] (only when non-trapping). */
        if (!has_trap_ovf_flag(ins->flags)) {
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
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = var_op;
                    ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                    return false; /* Let GVN number the resulting shl! */
                }
            }
            /* Fold (x << k) * C -> x * ((C << k) mod 2^bits): exact mod 2^bits identity
             * (eliminates shift per hash probe in LZ4_hash5 / ZSTD_hash6 / ZSTD_hash7). */
            {
                uint64_t shmul_c = 0u;
                PirOperand sh_var;
                bool has_shmul_c = false;
                if (has_b && a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
                    shmul_c = cb; sh_var = a; has_shmul_c = true;
                } else if (has_a && b.kind == PIR_OPER_VAL && b.u.val < ctx->nvals) {
                    shmul_c = ca; sh_var = b; has_shmul_c = true;
                }
                if (has_shmul_c) {
                    PirInstId sh_did = ctx->fn->values.data[sh_var.u.val].def_inst;
                    if (sh_did != PIR_INVALID_ID) {
                        const PirInst *sd = &ctx->fn->insts.data[sh_did];
                        uint64_t sh_k = 0u;
                        if (sd->op == PIR_OP_SHL && sd->operand_count == 2u &&
                            (sd->flags & PIR_FLAG_TRAP) == 0u &&
                            pir_type_eq(sd->ty, ins->ty) &&
                            get_int_const(ctx, sd->operands[1], bits, &sh_k) &&
                            ((sd->flags & PIR_FLAG_UNSAFE) == 0u || sh_k < (uint64_t)bits)) {
                            uint64_t k = sh_k & (uint64_t)(bits - 1u);
                            if (k > 0u && k < (uint64_t)bits) {
                                uint64_t bmask = pir_mask_bits(bits);
                                uint64_t new_c = (shmul_c << k) & bmask;
                                bool skip_small64 = false;
                                if (bits == 64u && new_c != 0u && (new_c & (new_c - 1u)) != 0u) {
                                    int64_t s_old = (int64_t)shmul_c;
                                    int64_t s_new = (int64_t)new_c;
                                    if (s_old >= -65536 && s_old <= 65535 &&
                                        (s_new < INT64_C(-2147483648) || s_new > INT64_C(2147483647))) {
                                        skip_small64 = true;
                                    }
                                }
                                if (!skip_small64) {
                                    if (new_c == 0u) {
                                        rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                                        return true;
                                    }
                                    PirOperand xop = sd->operands[0];
                                    if (xop.kind == PIR_OPER_VAL && xop.u.val < ctx->nvals) {
                                        xop.u.val = resolve_alias(ctx, xop.u.val);
                                    }
                                    xop.type = ins->ty;
                                    if (new_c == 1u && xop.kind == PIR_OPER_VAL) {
                                        gvn_alias_and_neutralize(ctx, ins, res, xop.u.val);
                                        return true;
                                    }
                                    if (new_c >= 2u && (new_c & (new_c - 1u)) == 0u &&
                                        xop.kind == PIR_OPER_VAL) {
                                        uint32_t sh = 0u;
                                        while ((new_c >> sh) > 1u) sh++;
                                        if (sh < bits) {
                                            ins->op          = PIR_OP_SHL;
                                            ins->flags       = PIR_FLAG_NONE;
                                            ins->operands[0] = xop;
                                            ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                                            ctx->changed     = true;
                                            return false;
                                        }
                                    }
                                    ins->flags       = PIR_FLAG_NONE;
                                    ins->operands[0] = xop;
                                    ins->operands[1] = pir_op_imm_i(new_c, false, ins->ty);
                                    ctx->changed     = true;
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
            /* Distribute mul(add/sub(x, k), C) -> add/sub(mul(x, C), k*C) for non-pow2
             * small constant strides (e.g. 2D/4D column-major array indexing like (x+k)*5). */
            if (ctx->aggressive && (bits == 64u || bits == 32u)) {
                uint64_t mul_c = 0u;
                PirOperand mvar;
                bool has_mc = false;
                if (has_b && cb >= 3u && cb <= 65536u && (cb & (cb - 1u)) != 0u && a.kind == PIR_OPER_VAL) {
                    mul_c = cb; mvar = a; has_mc = true;
                } else if (has_a && ca >= 3u && ca <= 65536u && (ca & (ca - 1u)) != 0u && b.kind == PIR_OPER_VAL) {
                    mul_c = ca; mvar = b; has_mc = true;
                }
                if (has_mc && mvar.u.val < ctx->nvals) {
                    PirInstId aid = ctx->fn->values.data[mvar.u.val].def_inst;
                    if (aid != PIR_INVALID_ID) {
                        const PirInst *ad = &ctx->fn->insts.data[aid];
                        if ((ad->op == PIR_OP_ADD || ad->op == PIR_OP_SUB) && ad->operand_count == 2u &&
                            pir_type_eq(ad->ty, ins->ty) &&
                            (ad->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                            PirOperand x_op;
                            int64_t delta = 0;
                            bool ok_k = false;
                            uint64_t kc = 0u;
                            if (ad->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ad->operands[1], bits, &kc)) {
                                x_op = ad->operands[0];
                                delta = pir_sext_bits(kc, bits);
                                if (ad->op == PIR_OP_SUB) {
                                    if (delta != INT64_MIN) { delta = -delta; ok_k = true; }
                                } else {
                                    ok_k = true;
                                }
                            } else if (ad->op == PIR_OP_ADD && ad->operands[1].kind == PIR_OPER_VAL &&
                                       get_int_const(ctx, ad->operands[0], bits, &kc)) {
                                x_op = ad->operands[1];
                                delta = pir_sext_bits(kc, bits);
                                ok_k = true;
                            }
                            if (ok_k && delta != 0 && delta >= -65536 && delta <= 65536) {
                                x_op.u.val = resolve_alias(ctx, x_op.u.val);
                                PirType ty = ins->ty;
                                PirOperand c_imm = pir_op_imm_i(mul_c, false, ty);
                                PirOperand pops[2] = { x_op, c_imm };
                                PirInst probe = pir_make_inst(PIR_OP_MUL, ty, 0u, 0u);
                                probe.flags = PIR_FLAG_NONE;
                                probe.operand_count = 2u;
                                PirValueId mv = gvn_lookup_expr(ctx, &probe, pops);
                                if (mv != PIR_INVALID_ID) {
                                    int64_t scaled = delta * (int64_t)mul_c;
                                    ins->op          = (scaled < 0) ? PIR_OP_SUB : PIR_OP_ADD;
                                    ins->flags       = PIR_FLAG_NONE;
                                    ins->operands[0] = pir_op_val(mv, ty);
                                    ins->operands[1] = pir_op_imm_i((uint64_t)(scaled < 0 ? -scaled : scaled),
                                                                    false, ty);
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    /* Strength reduction: unsigned div_u/rem_u by non-zero constant (never traps). */
    if ((ins->op == PIR_OP_DIV_U || ins->op == PIR_OP_REM_U) && has_b && cb != 0u) {
        if (cb == 1u) {
            if (ins->op == PIR_OP_DIV_U && a.kind == PIR_OPER_VAL) {
                gvn_alias_and_neutralize(ctx, ins, res, a.u.val);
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
                    ins->flags       = PIR_FLAG_NONE;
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
        /* Granlund-Montgomery constant unsigned division/remainder via mul_wide_u. */
        /* Narrow unsigned Granlund-Montgomery via single 32-bit mul (no mul_wide needed;
         * handles i8/i16 on all 32/64-bit HW-mul targets including Cortex-M0, and i32
         * operands whose upper 16 bits are known zero when !has_mul_wide). */
        bool has_mul32_u = pir_target_has_hw_mul32(ctx->target);
        uint32_t nbits_u = 0u;
        if (ctx->aggressive && ctx->lower_divrem && has_mul32_u &&
            a.kind == PIR_OPER_VAL && cb >= 3u && (cb & (cb - 1u)) != 0u) {
            if (bits == 8u || bits == 16u) {
                nbits_u = bits;
            } else if (bits == 32u && !ctx->target->caps.has_mul_wide && cb < 32768u &&
                       (gvn_known_zero_bits_op(ctx, a, 32u, 0) & UINT64_C(0xFFFF0000)) == UINT64_C(0xFFFF0000)) {
                nbits_u = 16u;
            }
        }
        if (nbits_u > 0u) {
            bool killed = false;
            if (gvn_emit_narrow_udiv_gm(ctx, blk_id, j_io, iid, res, a, bits, nbits_u,
                                        cb, ins->op == PIR_OP_REM_U, &killed)) {
                return killed;
            }
        }
        if (ctx->aggressive && ctx->lower_divrem && ctx->target && ctx->target->caps.has_mul_wide &&
            (bits == 32u || bits == 64u) && bits <= ctx->target->caps.max_int_bits &&
            a.kind == PIR_OPER_VAL && cb >= 3u && (cb & (cb - 1u)) != 0u) {
            PirType ty = ins->ty;
            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
            bool is_rem = (ins->op == PIR_OP_REM_U);
            uint64_t two_p = UINT64_C(1) << (bits - 1u);
            if (cb > two_p) {
                /* 2*cb > 2^bits: quotient is 0 or 1, remainder is a or a - cb. */
                PirValueId ge = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_CMP_GE_U, ty,
                                                    pir_type_scalar(PIR_SCALAR_I8), PIR_FLAG_NONE,
                                                    a, pir_op_imm_i(cb, false, ty), sline, sloc, "duge");
                if (!is_rem) {
                    ins = &ctx->fn->insts.data[iid];
                    ins->op            = PIR_OP_ZEXT;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                    ins->operands[0]   = pir_op_val(ge, pir_type_scalar(PIR_SCALAR_I8));
                    ins->operand_count = 1u;
                    return false;
                }
                PirValueId diff = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ty, ty, PIR_FLAG_NONE,
                                                      a, pir_op_imm_i(cb, false, ty), sline, sloc, "dur");
                ins = &ctx->fn->insts.data[iid];
                ins->op            = PIR_OP_SELECT;
                ins->flags         = PIR_FLAG_NONE;
                ins->operands      = pir_alloc_ops(ctx->mod, 3u);
                ins->operands[0]   = pir_op_val(ge, pir_type_scalar(PIR_SCALAR_I8));
                ins->operands[1]   = pir_op_val(diff, ty);
                ins->operands[2]   = a;
                ins->operand_count = 3u;
                return false;
            }
            uint64_t magic = 0u;
            uint32_t sh = 0u;
            bool add_ind = false;
            if (gvn_magic_u(cb, bits, &magic, &sh, &add_ind)) {
                PirValueId mv = gvn_emit_const_before(ctx, blk_id, j_io, ty, magic, sline, sloc, "dum");
                PirValueId q = gvn_emit_mul_wide_hi(ctx, blk_id, j_io, PIR_OP_MUL_WIDE_U, ty,
                                                    a, pir_op_val(mv, ty), sline, sloc);
                if (add_ind) {
                    PirValueId t1 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ty, ty, PIR_FLAG_NONE,
                                                        a, pir_op_val(q, ty), sline, sloc, "dut1");
                    PirValueId t2 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                                        pir_op_val(t1, ty), pir_op_imm_i(1u, false, ty),
                                                        sline, sloc, "dut2");
                    q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(t2, ty), pir_op_val(q, ty), sline, sloc, "dut3");
                    sh -= 1u;
                }
                if (!is_rem) {
                    if (sh == 0u) {
                        ins = &ctx->fn->insts.data[iid];
                        gvn_alias_and_neutralize(ctx, ins, res, q);
                        return true;
                    }
                    ins = &ctx->fn->insts.data[iid];
                    ins->op          = PIR_OP_SHR;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = pir_op_val(q, ty);
                    ins->operands[1] = pir_op_imm_i(sh, false, ty);
                    return false;
                }
                if (sh > 0u) {
                    q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(q, ty), pir_op_imm_i(sh, false, ty),
                                            sline, sloc, "duq");
                }
                PirValueId dv = gvn_emit_const_before(ctx, blk_id, j_io, ty, cb, sline, sloc, "dud");
                PirValueId prod = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ty, ty, PIR_FLAG_NONE,
                                                      pir_op_val(q, ty), pir_op_val(dv, ty),
                                                      sline, sloc, "dup");
                ins = &ctx->fn->insts.data[iid];
                ins->op          = PIR_OP_SUB;
                ins->flags       = PIR_FLAG_NONE;
                ins->operands[0] = a;
                ins->operands[1] = pir_op_val(prod, ty);
                return false;
            }
        }
    }
    /* Signed div_s/rem_s by constant (1, +2^k, or Granlund-Montgomery magic multiplier). */
    if ((ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_REM_S) && has_b) {
        int64_t sb = pir_sext_bits(cb, bits);
        if (sb == 1) {
            if (ins->op == PIR_OP_DIV_S && a.kind == PIR_OPER_VAL) {
                gvn_alias_and_neutralize(ctx, ins, res, a.u.val);
                return true;
            }
            if (ins->op == PIR_OP_REM_S) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
        }
        bool is_rem = (ins->op == PIR_OP_REM_S);
        bool has_srange = false;
        int64_t alo_nn = 0, ahi_nn = 0;
        bool known_nonneg = false;
        if (a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
            if (gvn_get_srange(ctx, a, bits, &alo_nn, &ahi_nn)) {
                has_srange = true;
                if (alo_nn >= 0) known_nonneg = true;
            }
            if (!known_nonneg) {
                PirInstId aid = ctx->fn->values.data[a.u.val].def_inst;
                if (aid != PIR_INVALID_ID && gvn_is_known_nonneg(ctx, &ctx->fn->insts.data[aid], bits)) {
                    known_nonneg = true;
                }
            }
        }
        /* Record exact remainder range before strength-reducing REM_S away. */
        if (is_rem && sb != 0 && sb != gvn_smin(bits)) {
            int64_t mag = (sb < 0) ? -sb : sb;
            gvn_narrow_range(ctx, res, bits, known_nonneg ? 0 : -(mag - 1), mag - 1);
        }
        /* Fast exact range folds for bounded signed dividend against positive constant divisor. */
        if (has_srange && sb > 0 && a.kind == PIR_OPER_VAL) {
            if (alo_nn > -sb && ahi_nn < sb) {
                if (!is_rem) {
                    rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                    return true;
                }
                gvn_alias_and_neutralize(ctx, ins, res, a.u.val);
                return true;
            }
            if (is_rem && alo_nn >= 0 && sb <= gvn_smax(bits) / 2 && ahi_nn < sb * 2) {
                PirType ty = ins->ty;
                uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                PirValueId dv = gvn_emit_const_before(ctx, blk_id, j_io, ty, cb, sline, sloc, "dsd");
                PirValueId ge = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_CMP_GE_S, ty,
                                                    pir_type_scalar(PIR_SCALAR_I8), PIR_FLAG_NONE,
                                                    a, pir_op_val(dv, ty), sline, sloc, "dsge");
                PirValueId diff = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ty, ty, PIR_FLAG_NONE,
                                                      a, pir_op_val(dv, ty), sline, sloc, "dsr");
                ins = &ctx->fn->insts.data[iid];
                ins->op            = PIR_OP_SELECT;
                ins->flags         = PIR_FLAG_NONE;
                ins->operands      = pir_alloc_ops(ctx->mod, 3u);
                ins->operands[0]   = pir_op_val(ge, pir_type_scalar(PIR_SCALAR_I8));
                ins->operands[1]   = pir_op_val(diff, ty);
                ins->operands[2]   = a;
                ins->operand_count = 3u;
                return false;
            }
        }
        if (sb >= 2 && ((uint64_t)sb & ((uint64_t)sb - 1u)) == 0u &&
            a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
            uint32_t sh = 0u;
            while (((uint64_t)sb >> sh) > 1u) sh++;
            if (sh > 0u && sh < bits) {
                if (known_nonneg) {
                    if (!is_rem) {
                        ins->op          = PIR_OP_SHR;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = a;
                        ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                    } else {
                        ins->op          = PIR_OP_AND;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = a;
                        ins->operands[1] = pir_op_imm_i((uint64_t)sb - 1u, false, ins->ty);
                    }
                    return false;
                }
                if (ctx->aggressive && ctx->lower_divrem && ctx->target &&
                    bits >= 8u && bits <= ctx->target->caps.max_int_bits) {
                    /* Exact signed division/remainder by 2^sh: q = (a + ((a < 0) ? (2^sh - 1) : 0)) >>s sh. */
                    PirType ty = ins->ty;
                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                    PirValueId bias;
                    if (sh == 1u) {
                        bias = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                                   a, pir_op_imm_i(bits - 1u, false, ty),
                                                   sline, sloc, "dsb");
                    } else {
                        PirValueId sgn = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SAR, ty, ty, PIR_FLAG_NONE,
                                                             a, pir_op_imm_i(bits - 1u, false, ty),
                                                             sline, sloc, "dss");
                        bias = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                                   pir_op_val(sgn, ty), pir_op_imm_i(bits - sh, false, ty),
                                                   sline, sloc, "dsb");
                    }
                    PirValueId adj = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ty, ty, PIR_FLAG_NONE,
                                                         a, pir_op_val(bias, ty), sline, sloc, "dsa");
                    if (!is_rem) {
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = PIR_OP_SAR;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(adj, ty);
                        ins->operands[1] = pir_op_imm_i(sh, false, ty);
                        return false;
                    }
                    PirValueId mask_hi = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, ty, ty, PIR_FLAG_NONE,
                                                             pir_op_val(adj, ty),
                                                             pir_op_imm_i((UINT64_C(0) - (uint64_t)sb) & pir_mask_bits(bits), false, ty),
                                                             sline, sloc, "dsm");
                    ins = &ctx->fn->insts.data[iid];
                    ins->op          = PIR_OP_SUB;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = a;
                    ins->operands[1] = pir_op_val(mask_hi, ty);
                    return false;
                }
            }
        }
        /* Narrow signed Granlund-Montgomery via single 32-bit mul (no mul_wide needed;
         * handles i8/i16 on all 32/64-bit HW-mul targets including Cortex-M0, and bounded
         * i32 operands fitting in u16/i16 when !has_mul_wide). */
        bool has_mul32_s = pir_target_has_hw_mul32(ctx->target);
        if (ctx->aggressive && ctx->lower_divrem && has_mul32_s && a.kind == PIR_OPER_VAL) {
            /* Subcase 1: i32 without mul_wide whose range fits in u16 [0, 65535] and sb in [3, 32767]. */
            if (bits == 32u && !ctx->target->caps.has_mul_wide && has_srange &&
                alo_nn >= 0 && ahi_nn <= 65535 && sb >= 3 && sb < 32768 &&
                ((uint64_t)sb & ((uint64_t)sb - 1u)) != 0u) {
                bool killed = false;
                if (gvn_emit_narrow_udiv_gm(ctx, blk_id, j_io, iid, res, a, 32u, 16u,
                                            (uint64_t)sb, is_rem, &killed)) {
                    return killed;
                }
            }
            /* Subcase 2: i8/i16 (all HW-mul32 targets) or i32 in [-32768, 32767] (!has_mul_wide). */
            uint32_t nbits_s = 0u;
            if (bits == 8u || bits == 16u) {
                nbits_s = bits;
            } else if (bits == 32u && !ctx->target->caps.has_mul_wide && has_srange &&
                       alo_nn >= -32768 && ahi_nn <= 32767 &&
                       sb > -32768 && sb < 32768) {
                nbits_s = 16u;
            }
            if (nbits_s > 0u) {
                uint64_t magic = 0u;
                uint32_t sh = 0u;
                if (gvn_magic_s(sb, nbits_s, &magic, &sh)) {
                    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                    uint64_t two_p = UINT64_C(1) << (nbits_s - 1u);
                    PirOperand a32 = a;
                    if (bits < 32u) {
                        PirValueId asx = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_SEXT, ti32, a, sline, sloc, "dsx");
                        a32 = pir_op_val(asx, ti32);
                    }
                    uint64_t m32_u = (uint64_t)pir_sext_bits(magic, nbits_s) & UINT64_C(0xFFFFFFFF);
                    PirValueId mv = gvn_emit_const_before(ctx, blk_id, j_io, ti32, m32_u, sline, sloc, "dsm");
                    PirValueId prod = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ti32, ti32, PIR_FLAG_NONE,
                                                          a32, pir_op_val(mv, ti32), sline, sloc, "dsmul");
                    PirValueId q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SAR, ti32, ti32, PIR_FLAG_NONE,
                                                         pir_op_val(prod, ti32), pir_op_imm_i(nbits_s, false, ti32),
                                                         sline, sloc, "dshi");
                    if (sb > 0 && (magic & two_p) != 0u) {
                        q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ti32, ti32, PIR_FLAG_NONE,
                                                  pir_op_val(q32, ti32), a32, sline, sloc, "dsc");
                    } else if (sb < 0 && (magic & two_p) == 0u) {
                        q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ti32, ti32, PIR_FLAG_NONE,
                                                  pir_op_val(q32, ti32), a32, sline, sloc, "dsc");
                    }
                    if (sh > 0u) {
                        q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SAR, ti32, ti32, PIR_FLAG_NONE,
                                                  pir_op_val(q32, ti32), pir_op_imm_i(sh, false, ti32),
                                                  sline, sloc, "dsq");
                    }
                    if (!(known_nonneg && sb > 0)) {
                        PirValueId sgn = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ti32, ti32, PIR_FLAG_NONE,
                                                             pir_op_val(q32, ti32), pir_op_imm_i(31u, false, ti32),
                                                             sline, sloc, "dsg");
                        q32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ti32, ti32, PIR_FLAG_NONE,
                                                  pir_op_val(q32, ti32), pir_op_val(sgn, ti32),
                                                  sline, sloc, "dsqf");
                    }
                    PirValueId out32 = q32;
                    if (is_rem) {
                        uint64_t sb32_u = (uint64_t)sb & UINT64_C(0xFFFFFFFF);
                        PirValueId dv = gvn_emit_const_before(ctx, blk_id, j_io, ti32, sb32_u, sline, sloc, "dsd");
                        PirValueId qp = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ti32, ti32, PIR_FLAG_NONE,
                                                            pir_op_val(q32, ti32), pir_op_val(dv, ti32),
                                                            sline, sloc, "dsp");
                        out32 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ti32, ti32, PIR_FLAG_NONE,
                                                    a32, pir_op_val(qp, ti32), sline, sloc, "dsr");
                    }
                    ins = &ctx->fn->insts.data[iid];
                    if (bits < 32u) {
                        ins->op            = PIR_OP_TRUNC;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                        ins->operands[0]   = pir_op_val(out32, ti32);
                        ins->operand_count = 1u;
                        return false;
                    }
                    gvn_alias_and_neutralize(ctx, ins, res, out32);
                    return true;
                }
            }
        }
        /* Granlund-Montgomery constant signed division/remainder via mul_wide_s. */
        if (ctx->aggressive && ctx->lower_divrem && ctx->target && ctx->target->caps.has_mul_wide &&
            (bits == 32u || bits == 64u) && bits <= ctx->target->caps.max_int_bits &&
            a.kind == PIR_OPER_VAL) {
            uint64_t magic = 0u;
            uint32_t sh = 0u;
            if (gvn_magic_s(sb, bits, &magic, &sh)) {
                PirType ty = ins->ty;
                uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                uint64_t two_p = UINT64_C(1) << (bits - 1u);
                PirValueId mv = gvn_emit_const_before(ctx, blk_id, j_io, ty, magic, sline, sloc, "dsm");
                PirValueId q = gvn_emit_mul_wide_hi(ctx, blk_id, j_io, PIR_OP_MUL_WIDE_S, ty,
                                                    a, pir_op_val(mv, ty), sline, sloc);
                if (sb > 0 && (magic & two_p) != 0u) {
                    q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(q, ty), a, sline, sloc, "dsc");
                } else if (sb < 0 && (magic & two_p) == 0u) {
                    q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(q, ty), a, sline, sloc, "dsc");
                }
                if (known_nonneg && sb > 0) {
                    if (!is_rem) {
                        if (sh == 0u) {
                            ins = &ctx->fn->insts.data[iid];
                            gvn_alias_and_neutralize(ctx, ins, res, q);
                            return true;
                        }
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = PIR_OP_SAR;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(q, ty);
                        ins->operands[1] = pir_op_imm_i(sh, false, ty);
                        return false;
                    }
                    if (sh > 0u) {
                        q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SAR, ty, ty, PIR_FLAG_NONE,
                                                pir_op_val(q, ty), pir_op_imm_i(sh, false, ty),
                                                sline, sloc, "dsq");
                    }
                } else {
                    if (sh > 0u) {
                        q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SAR, ty, ty, PIR_FLAG_NONE,
                                                pir_op_val(q, ty), pir_op_imm_i(sh, false, ty),
                                                sline, sloc, "dsq");
                    }
                    PirValueId sgn = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SHR, ty, ty, PIR_FLAG_NONE,
                                                         pir_op_val(q, ty), pir_op_imm_i(bits - 1u, false, ty),
                                                         sline, sloc, "dsg");
                    if (!is_rem) {
                        ins = &ctx->fn->insts.data[iid];
                        ins->op          = PIR_OP_ADD;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = pir_op_val(q, ty);
                        ins->operands[1] = pir_op_val(sgn, ty);
                        return false;
                    }
                    q = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_ADD, ty, ty, PIR_FLAG_NONE,
                                            pir_op_val(q, ty), pir_op_val(sgn, ty), sline, sloc, "dsqf");
                }
                PirValueId dv = gvn_emit_const_before(ctx, blk_id, j_io, ty, cb, sline, sloc, "dsd");
                PirValueId prod = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_MUL, ty, ty, PIR_FLAG_NONE,
                                                      pir_op_val(q, ty), pir_op_val(dv, ty),
                                                      sline, sloc, "dsp");
                ins = &ctx->fn->insts.data[iid];
                ins->op          = PIR_OP_SUB;
                ins->flags       = PIR_FLAG_NONE;
                ins->operands[0] = a;
                ins->operands[1] = pir_op_val(prod, ty);
                return false;
            }
        }
    }
    /* Signed div_s/rem_s with provably non-negative dividend and strictly positive divisor
     * is bit-identical to div_u/rem_u (no INT_MIN/-1 overflow or negative rounding fixup). */
    if (ctx->aggressive && (ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_REM_S)) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (gvn_get_srange(ctx, a, bits, &alo, &ahi) && alo >= 0 &&
            gvn_get_srange(ctx, b, bits, &blo, &bhi) && blo >= 1) {
            ins->op     = (ins->op == PIR_OP_DIV_S) ? PIR_OP_DIV_U : PIR_OP_REM_U;
            ins->flags &= (uint32_t)PIR_FLAG_UNSAFE;
            return false;
        }
    }
    return false;
}

static bool try_simplify_identity(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io, PirInstId iid) {
    PirInst *ins = &ctx->fn->insts.data[iid];
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;

    if (ins->op == PIR_OP_BITCAST && ins->operand_count == 1u) {
        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
            PirValueId sv = ins->operands[0].u.val;
            if (pir_type_eq(ctx->fn->values.data[sv].type, ins->ty)) {
                gvn_set_alias(ctx, res, sv);
                return true;
            }
            PirInstId did = ctx->fn->values.data[sv].def_inst;
            if (did != PIR_INVALID_ID) {
                PirInst *d = &ctx->fn->insts.data[did];
                if (d->op == PIR_OP_BITCAST && d->operand_count == 1u &&
                    d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < ctx->nvals &&
                    !(ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR)) {
                    PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
                    if (xv < ctx->nvals && pir_type_eq(ctx->fn->values.data[xv].type, ins->ty)) {
                        gvn_set_alias(ctx, res, xv);
                        return true;
                    }
                }
                /* Fold bitcast.f64(load.i64(p)) -> load.f64(p) and
                 * bitcast.f32(load.i32(p)) -> load.f32(p) when the load is single-use,
                 * non-volatile, and non-atomic, preserving alignment at the load's site. */
                if (d->op == PIR_OP_LOAD && d->operand_count == 1u &&
                    d->flags == PIR_FLAG_NONE &&
                    d->results[0] == sv && d->results[1] == PIR_INVALID_ID &&
                    ins->ty.kind == PIR_TYPE_SCALAR && d->ty.kind == PIR_TYPE_SCALAR &&
                    ((ins->ty.u.scalar == PIR_SCALAR_F64 && d->ty.u.scalar == PIR_SCALAR_I64) ||
                     (ins->ty.u.scalar == PIR_SCALAR_F32 && d->ty.u.scalar == PIR_SCALAR_I32)) &&
                    (!ctx->target ||
                     (ctx->target->caps.has_hw_fp &&
                      (ins->ty.u.scalar != PIR_SCALAR_F64 || ctx->target->caps.has_hw_f64))) &&
                    ctx->use_counts && ctx->use_counts[sv] == 1u &&
                    ctx->alias[sv] == PIR_INVALID_ID) {
                    if (d->align == 0u && ctx->target) {
                        PirTypeLayout ly_old = pir_type_layout(ctx->mod, ctx->target, d->ty);
                        PirTypeLayout ly_new = pir_type_layout(ctx->mod, ctx->target, ins->ty);
                        if (ly_old.align != ly_new.align && ly_old.align > 0u) {
                            d->align = ly_old.align;
                        }
                    }
                    d->ty = ins->ty;
                    ctx->fn->values.data[sv].type = ins->ty;
                    ctx->consts[sv].is_int   = false;
                    ctx->consts[sv].is_float = false;
                    if (ctx->ranges) {
                        ctx->ranges[sv].valid = false;
                        for (uint32_t rk = 0u; rk < ctx->range_undo.len; ++rk) {
                            if (ctx->range_undo.data[rk].val == sv) {
                                ctx->range_undo.data[rk].prev.valid = false;
                            }
                        }
                    }
                    if (ctx->has_dbg) {
                        for (uint32_t db_i = 0u; db_i < ctx->fn->blocks.len; ++db_i) {
                            const PirBlock *dblk = &ctx->fn->blocks.data[db_i];
                            for (uint32_t dj = 0u; dj < dblk->insts.len; ++dj) {
                                PirInst *di = &ctx->fn->insts.data[dblk->insts.data[dj]];
                                if (di->op == PIR_OP_DBG_VALUE && di->operand_count >= 1u &&
                                    di->operands[0].kind == PIR_OPER_VAL &&
                                    di->operands[0].u.val == sv) {
                                    pir_dbg_value_set_undef(di, ins->ty);
                                }
                            }
                        }
                    }
                    ins->op          = PIR_OP_COPY;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = pir_op_val(sv, ins->ty);
                    gvn_set_alias(ctx, res, sv);
                    return true;
                }
            }
        }
        return gvn_fold_float(ctx, ins);
    }
    if (ins->op == PIR_OP_TRUNC || ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) {
        return gvn_fold_cast(ctx, ins, res);
    }
    if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U) {
        return gvn_fold_cmp(ctx, blk_id, j_io, iid, res);
    }
    if (ins->op == PIR_OP_SELECT) {
        if (gvn_fold_select(ctx, blk_id, j_io, iid, ins, res)) return true;
        ins = &ctx->fn->insts.data[iid];
        if (ins->op == PIR_OP_OR || ins->op == PIR_OP_AND || ins->op == PIR_OP_SHL) {
            return gvn_fold_arith_sr(ctx, blk_id, j_io, iid, res);
        }
        return false;
    }
    if (ins->op == PIR_OP_PTR_ADD) {
        return gvn_fold_ptr_add(ctx, blk_id, j_io, iid, ins, res);
    }
    if (ins->op == PIR_OP_SITOFP || ins->op == PIR_OP_UITOFP ||
        ins->op == PIR_OP_FPEXT || ins->op == PIR_OP_FPTRUNC ||
        ins->op == PIR_OP_FNEG || ins->op == PIR_OP_FADD ||
        ins->op == PIR_OP_FSUB || ins->op == PIR_OP_FMUL ||
        ins->op == PIR_OP_FDIV ||
        (ins->op >= PIR_OP_FCMP_OEQ && ins->op <= PIR_OP_FCMP_UGE)) {
        return gvn_fold_float(ctx, ins);
    }
    if (ctx->aggressive && ins->op == PIR_OP_POPCNT && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
        PirValueId pv = resolve_alias(ctx, ins->operands[0].u.val);
        PirInstId pdid = ctx->fn->values.data[pv].def_inst;
        if (pdid != PIR_INVALID_ID) {
            const PirInst *pd = &ctx->fn->insts.data[pdid];
            if ((pd->op == PIR_OP_BSWAP || pd->op == PIR_OP_BITREV) &&
                pd->operand_count == 1u && pir_type_eq(pd->ty, ins->ty)) {
                PirOperand x_op = pd->operands[0];
                if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
                    x_op.u.val = resolve_alias(ctx, x_op.u.val);
                }
                ins->operands[0] = x_op;
                ctx->changed     = true;
                if (ctx->use_counts) {
                    if (pv < ctx->nvals && ctx->use_counts[pv] > 0u) ctx->use_counts[pv]--;
                    if (x_op.kind == PIR_OPER_VAL && x_op.u.val < ctx->nvals) {
                        ctx->use_counts[x_op.u.val]++;
                    }
                }
                return false;
            }
        }
    }
    return gvn_fold_arith_sr(ctx, blk_id, j_io, iid, res);
}

static bool entry_matches(const GvnEntry *e, const PirInst *ins, const PirOperand *canon_ops) {
    if (e->op != ins->op || !pir_type_eq(e->ty, ins->ty) || e->flags != gvn_canon_flags(ins) ||
        e->imm_u64 != ins->imm_u64 || e->op_count != ins->operand_count) {
        return false;
    }
    for (uint32_t i = 0u; i < e->op_count; ++i) {
        if (!pir_operand_eq_exact(e->ops[i], canon_ops[i])) return false;
    }
    return true;
}

bool pir_sig_matches_callee(const PirSigDef *sig, const PirFunction *callee) {
    if (sig->cc != callee->cc || sig->is_variadic != callee->is_variadic ||
        sig->param_count != callee->param_count) {
        return false;
    }
    if ((sig->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) !=
        (callee->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT))) {
        return false;
    }
    if ((sig->attrs & PIR_FATTR_RETURNS_TWICE) != 0u &&
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) == 0u) {
        return false;
    }
    if (!pir_cabi_ret_eq(&sig->cabi_ret, &callee->cabi_ret)) {
        return false;
    }
    uint32_t srcnt = pir_sig_ret_count(sig);
    uint32_t crcnt = pir_fn_ret_count(callee);
    if (srcnt != crcnt) return false;
    for (uint32_t r = 0u; r < srcnt; ++r) {
        if (!pir_type_eq(pir_sig_ret_type(sig, r), pir_fn_ret_type(callee, r))) return false;
    }
    const uint32_t abi_pattrs = PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT;
    for (uint32_t i = 0u; i < sig->param_count; ++i) {
        if ((sig->params[i].attrs & abi_pattrs) != (callee->params[i].attrs & abi_pattrs) ||
            !pir_param_abi_eq(&sig->params[i], &callee->params[i])) {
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
    GvnRange   *nr = ctx->ranges
                     ? (GvnRange *)realloc(ctx->ranges, needed * sizeof(GvnRange))
                     : NULL;
    bool       *nn = ctx->nonnull
                     ? (bool *)realloc(ctx->nonnull, needed * sizeof(bool))
                     : NULL;
    uint32_t   *uc = ctx->use_counts
                     ? (uint32_t *)realloc(ctx->use_counts, needed * sizeof(uint32_t))
                     : NULL;
    if (!na || !nc || (ctx->ranges && !nr) || (ctx->nonnull && !nn) ||
        (ctx->use_counts && !uc)) {
        abort();
    }
    for (uint32_t v = ctx->nvals; v < needed; ++v) {
        na[v] = PIR_INVALID_ID;
        memset(&nc[v], 0, sizeof(ConstVal));
        if (nr) memset(&nr[v], 0, sizeof(GvnRange));
        if (nn) nn[v] = false;
        if (uc) uc[v] = 0u;
    }
    ctx->alias      = na;
    ctx->consts     = nc;
    ctx->ranges     = nr;
    ctx->nonnull    = nn;
    ctx->use_counts = uc;
    ctx->nvals      = needed;
}

static void gvn_invalidate_val_entry(GvnCtx *ctx, const PirInst *old_di,
                                     const PirOperand *old_ops, PirValueId v) {
    if (ctx->bucket_cap > 0u && old_di->operand_count <= 3u) {
        PirOperand canon[3];
        for (uint32_t k = 0u; k < old_di->operand_count; ++k) canon[k] = old_ops[k];
        if (old_di->operand_count == 2u && is_commutative(old_di) && op_less(canon[1], canon[0])) {
            PirOperand tmp = canon[0];
            canon[0] = canon[1];
            canon[1] = tmp;
        }
        uint32_t h = gvn_hash_inst(old_di, canon);
        uint32_t bi = h & (ctx->bucket_cap - 1u);
        bool found = false;
        for (uint32_t idx = ctx->buckets[bi]; idx != PIR_INVALID_ID;
             idx = ctx->table.data[idx].prev) {
            GvnEntry *e = &ctx->table.data[idx];
            if (e->val_id == v || e->val_id2 == v) {
                e->val_id  = PIR_INVALID_ID;
                e->val_id2 = PIR_INVALID_ID;
                found = true;
            }
        }
        if (!found) {
            for (uint32_t idx = 0u; idx < ctx->table.len; ++idx) {
                GvnEntry *e = &ctx->table.data[idx];
                if (e->val_id == v || e->val_id2 == v) {
                    e->val_id  = PIR_INVALID_ID;
                    e->val_id2 = PIR_INVALID_ID;
                }
            }
        }
    }
    if (v < ctx->nvals) {
        ctx->consts[v].is_int   = false;
        ctx->consts[v].is_float = false;
        if (ctx->ranges) {
            ctx->ranges[v].valid = false;
            for (uint32_t k = 0u; k < ctx->range_undo.len; ++k) {
                if (ctx->range_undo.data[k].val == v) {
                    ctx->range_undo.data[k].prev.valid = false;
                }
            }
        }
    }
}

static const GvnEntry *gvn_lookup_entry(const GvnCtx *ctx, const PirInst *ins,
                                        const PirOperand *canon) {
    if (ctx->bucket_cap == 0u) return NULL;
    uint32_t h = gvn_hash_inst(ins, canon);
    uint32_t bi = h & (ctx->bucket_cap - 1u);
    for (uint32_t idx = ctx->buckets[bi]; idx != PIR_INVALID_ID;
         idx = ctx->table.data[idx].prev) {
        if (ctx->table.data[idx].val_id != PIR_INVALID_ID &&
            ctx->table.data[idx].hash == h &&
            entry_matches(&ctx->table.data[idx], ins, canon)) {
            return &ctx->table.data[idx];
        }
    }
    return NULL;
}

static PirValueId gvn_lookup_expr(const GvnCtx *ctx, const PirInst *ins, const PirOperand *canon) {
    const GvnEntry *e = gvn_lookup_entry(ctx, ins, canon);
    return e ? e->val_id : PIR_INVALID_ID;
}

static void gvn_insert_entry2(GvnCtx *ctx, const PirInst *ins, const PirOperand *canon,
                              PirValueId val_id, PirValueId val_id2) {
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
    e.flags    = gvn_canon_flags(ins);
    e.imm_u64  = ins->imm_u64;
    e.op_count = ins->operand_count;
    for (uint32_t k = 0u; k < ins->operand_count; ++k) e.ops[k] = canon[k];
    e.val_id   = val_id;
    e.val_id2  = val_id2;
    e.hash     = h;
    e.prev     = ctx->buckets[bi];
    uint32_t new_idx = ctx->table.len;
    PIR_VEC_PUSH(&ctx->table, e);
    ctx->buckets[bi] = new_idx;
}

static void gvn_insert_entry(GvnCtx *ctx, const PirInst *ins, const PirOperand *canon,
                             PirValueId val_id) {
    gvn_insert_entry2(ctx, ins, canon, val_id, PIR_INVALID_ID);
}

static PirInstId gvn_insert_inst_before(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInst new_ins) {
    if (ctx->use_counts) {
        for (uint32_t k = 0u; k < new_ins.operand_count; ++k) {
            if (new_ins.operands[k].kind == PIR_OPER_VAL &&
                new_ins.operands[k].u.val < ctx->nvals) {
                ctx->use_counts[new_ins.operands[k].u.val]++;
            }
        }
    }
    ctx->changed = true;
    uint32_t pos = *j_io;
    PirInstId new_iid = pir_block_insert_inst_at(ctx->fn, b, pos, new_ins);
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

    int64_t sc = pir_sext_bits(raw_c, pbits);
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

    uint32_t pbits = pir_scalar_int_bits(ins->ty);
    if (!ctx->target || ctx->target->ptr_bytes > 8u || pbits == 0u ||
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
    base_op.u.val       = resolve_alias(ctx, base_op.u.val);
    PirType    idx_ty   = ins->ty;
    PirType    ptr_ty   = ctx->fn->values.data[ins->results[0]].type;
    uint32_t   src_line = ins->src_line;
    uint32_t   loc_idx  = ins->loc_idx;

    bool use_base_first = false;
    if (ctx->target->ptr_bytes == 8u) {
        if (!ctx->reassoc_ptr64 || byte_off >= 0) {
            return;
        }
        uint32_t d_base = gvn_op_loop_depth(ctx, base_op);
        uint32_t d_idx  = gvn_op_loop_depth(ctx, idx_op);
        uint32_t d_cur  = gvn_blk_loop_depth(ctx, b);
        bool more_inv   = (d_base < d_idx) && (d_base < d_cur);
        bool is_scaled  = (shift_k > 0u);
        if (!more_inv && !is_scaled) {
            return;
        }
        use_base_first = true;
    }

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

    if (use_base_first) {
        PirOperand c_imm = (byte_off < 0)
                           ? pir_op_imm_i((uint64_t)(-byte_off), true, idx_ty)
                           : pir_op_imm_i((uint64_t)byte_off, false, idx_ty);
        PirInst ba_probe = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
        ba_probe.operand_count = 2u;
        PirOperand ba_ops[2] = { base_op, c_imm };
        ba_probe.flags = PIR_FLAG_NONE;
        PirValueId adj_v = gvn_lookup_expr(ctx, &ba_probe, ba_ops);
        if (adj_v == PIR_INVALID_ID) {
            ba_probe.flags = PIR_FLAG_INBOUNDS;
            adj_v = gvn_lookup_expr(ctx, &ba_probe, ba_ops);
        }
        if (adj_v == PIR_INVALID_ID) {
            adj_v = pir_fn_new_val(ctx->mod, ctx->fn, "pa_c", ptr_ty, b, PIR_INVALID_ID, 0u);
            gvn_grow_vals(ctx);
            ba_probe.flags       = PIR_FLAG_NONE;
            ba_probe.operands    = pir_alloc_ops(ctx->mod, 2u);
            ba_probe.operands[0] = ba_ops[0];
            ba_probe.operands[1] = ba_ops[1];
            ba_probe.results[0]  = adj_v;
            gvn_insert_inst_before(ctx, b, j_io, ba_probe);
            gvn_insert_entry(ctx, &ba_probe, ba_ops, adj_v);
        }
        PirInst *mut_ins = &ctx->fn->insts.data[iid];
        mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;
        mut_ins->operands[0] = pir_op_val(adj_v, ptr_ty);
        mut_ins->operands[1] = off_op;
        ctx->changed = true;
        return;
    }

    PirInst pa_probe = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
    pa_probe.operand_count = 2u;
    PirOperand pa_ops[2];
    pa_ops[0] = base_op;
    pa_ops[1] = off_op;

    pa_probe.flags = PIR_FLAG_NONE;
    PirValueId tmp_v = gvn_lookup_expr(ctx, &pa_probe, pa_ops);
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

static void gvn_apply_cond_fact(GvnCtx *ctx, PirOperand cond_op, bool is_true, int depth) {
    if (depth > 4 || cond_op.kind != PIR_OPER_VAL) return;
    PirValueId v = resolve_alias(ctx, cond_op.u.val);
    if (v >= ctx->nvals) return;
    uint32_t vbits = pir_scalar_int_bits(ctx->fn->values.data[v].type);
    if (vbits > 0u && vbits <= 64u) {
        if (!is_true) {
            gvn_narrow_range(ctx, v, vbits, 0, 0);
        } else {
            uint64_t hi_mask = pir_mask_bits(vbits) & ~UINT64_C(1);
            if ((gvn_known_zero_bits_op(ctx, pir_op_val(v, ctx->fn->values.data[v].type), vbits, 0) & hi_mask) == hi_mask) {
                gvn_narrow_range(ctx, v, vbits, 1, 1);
            }
        }
    }
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op == PIR_OP_OR && !is_true && d->operand_count == 2u) {
        gvn_apply_cond_fact(ctx, d->operands[0], false, depth + 1);
        gvn_apply_cond_fact(ctx, d->operands[1], false, depth + 1);
        return;
    }
    if (d->op == PIR_OP_AND && is_true && d->operand_count == 2u) {
        gvn_apply_cond_fact(ctx, d->operands[0], true, depth + 1);
        gvn_apply_cond_fact(ctx, d->operands[1], true, depth + 1);
        return;
    }
    if (d->op == PIR_OP_XOR && d->operand_count == 2u && vbits > 0u && vbits <= 64u) {
        uint64_t c = 0u;
        PirOperand other;
        bool ok = false;
        if (get_int_const(ctx, d->operands[1], vbits, &c) && c == 1u) { other = d->operands[0]; ok = true; }
        else if (get_int_const(ctx, d->operands[0], vbits, &c) && c == 1u) { other = d->operands[1]; ok = true; }
        if (ok && other.kind == PIR_OPER_VAL) {
            uint64_t hi_mask = pir_mask_bits(vbits) & ~UINT64_C(1);
            if ((gvn_known_zero_bits_op(ctx, other, vbits, 0) & hi_mask) == hi_mask) {
                gvn_apply_cond_fact(ctx, other, !is_true, depth + 1);
            }
        }
        return;
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
        gvn_apply_cond_fact(ctx, d->operands[0], is_true, depth + 1);
        return;
    }
    if (d->operand_count != 2u) return;
    /* Dominated overflow-flag == 0 facts from checked signed arithmetic. */
    if (!is_true && d->results[1] == v && d->results[0] != PIR_INVALID_ID &&
        (d->op == PIR_OP_ADD_OVF_S || d->op == PIR_OP_SUB_OVF_S || d->op == PIR_OP_MUL_OVF_S)) {
        uint32_t dbits = pir_scalar_int_bits(d->ty);
        if (dbits > 0u && dbits <= 64u) {
            int64_t dsmin = gvn_smin(dbits), dsmax = gvn_smax(dbits);
            if (d->op == PIR_OP_MUL_OVF_S &&
                d->operands[0].kind == PIR_OPER_VAL && d->operands[1].kind == PIR_OPER_VAL) {
                PirValueId x0 = resolve_alias(ctx, d->operands[0].u.val);
                PirValueId x1 = resolve_alias(ctx, d->operands[1].u.val);
                if (x0 == x1 && x0 < ctx->nvals) {
                    gvn_narrow_range(ctx, d->results[0], dbits, 0, dsmax);
                    int64_t r = (int64_t)gvn_isqrt_u64((uint64_t)dsmax);
                    gvn_narrow_range(ctx, x0, dbits, -r, r);
                }
            } else if (d->op == PIR_OP_ADD_OVF_S) {
                uint64_t kc = 0u;
                PirValueId xv = PIR_INVALID_ID;
                if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], dbits, &kc)) {
                    xv = resolve_alias(ctx, d->operands[0].u.val);
                } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], dbits, &kc)) {
                    xv = resolve_alias(ctx, d->operands[1].u.val);
                }
                if (xv != PIR_INVALID_ID && xv < ctx->nvals) {
                    int64_t sc = pir_sext_bits(kc, dbits);
                    if (sc > 0) {
                        gvn_narrow_range(ctx, xv, dbits, dsmin, dsmax - sc);
                        gvn_narrow_range(ctx, d->results[0], dbits, dsmin + sc, dsmax);
                    } else if (sc < 0 && sc > dsmin) {
                        gvn_narrow_range(ctx, xv, dbits, dsmin - sc, dsmax);
                        gvn_narrow_range(ctx, d->results[0], dbits, dsmin, dsmax + sc);
                    }
                }
            } else if (d->op == PIR_OP_SUB_OVF_S) {
                uint64_t kc = 0u;
                if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], dbits, &kc)) {
                    PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
                    int64_t sc = pir_sext_bits(kc, dbits);
                    if (xv < ctx->nvals) {
                        if (sc > 0) {
                            gvn_narrow_range(ctx, xv, dbits, dsmin + sc, dsmax);
                            gvn_narrow_range(ctx, d->results[0], dbits, dsmin, dsmax - sc);
                        } else if (sc < 0 && sc > dsmin) {
                            gvn_narrow_range(ctx, xv, dbits, dsmin, dsmax + sc);
                            gvn_narrow_range(ctx, d->results[0], dbits, dsmin - sc, dsmax);
                        }
                    }
                }
            }
        }
        return;
    }
    /* Dominated pointer non-null facts from cmp_eq.ptr / cmp_ne.ptr against null. */
    if (d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_PTR &&
        d->ty.addrspace == 0u && (d->op == PIR_OP_CMP_EQ || d->op == PIR_OP_CMP_NE)) {
        PirOpcode pop = d->op;
        if (!is_true && !pir_cmp_invert(pop, &pop)) return;
        if (pop == PIR_OP_CMP_NE) {
            if (d->operands[0].kind == PIR_OPER_VAL && gvn_op_is_null_ptr(ctx, d->operands[1])) {
                gvn_mark_nonnull(ctx, resolve_alias(ctx, d->operands[0].u.val));
            } else if (d->operands[1].kind == PIR_OPER_VAL && gvn_op_is_null_ptr(ctx, d->operands[0])) {
                gvn_mark_nonnull(ctx, resolve_alias(ctx, d->operands[1].u.val));
            }
        }
        return;
    }
    uint32_t cbits = pir_scalar_int_bits(d->ty);
    if (cbits == 0u || cbits > 64u) return;
    PirOpcode op = d->op;
    if (!is_true && !pir_cmp_invert(op, &op)) return;
    int64_t smin = gvn_smin(cbits), smax = gvn_smax(cbits);
    if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
        op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U) {
        /* Normalize GT_U/GE_U to LT_U/LE_U by swapping operand view. */
        PirOperand u_lo_op = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U) ? d->operands[0] : d->operands[1];
        PirOperand u_hi_op = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U) ? d->operands[1] : d->operands[0];
        bool is_strict = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GT_U);

        uint64_t c = 0u;
        if (u_lo_op.kind == PIR_OPER_VAL && get_int_const(ctx, u_hi_op, cbits, &c)) {
            bool has_umax = (!is_strict) || (c > 0u);
            uint64_t umax = is_strict ? (c - 1u) : c;
            PirValueId lv = resolve_alias(ctx, u_lo_op.u.val);
            if (has_umax && umax <= (uint64_t)smax) {
                gvn_narrow_range(ctx, lv, cbits, 0, (int64_t)umax);
            }
            /* Unwrap shifted unsigned range checks: (x - lo) <=_u span -> x in [lo, lo + span]. */
            if (has_umax && umax <= (uint64_t)INT64_MAX && lv < ctx->fn->values.len) {
                PirInstId ldid = ctx->fn->values.data[lv].def_inst;
                if (ldid != PIR_INVALID_ID) {
                    const PirInst *ld = &ctx->fn->insts.data[ldid];
                    if ((ld->op == PIR_OP_SUB || ld->op == PIR_OP_ADD) &&
                        ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == cbits) {
                        uint64_t kc = 0u, lo_raw = 0u;
                        PirValueId xv = PIR_INVALID_ID;
                        uint64_t cmask = pir_mask_bits(cbits);
                        if (ld->op == PIR_OP_SUB && ld->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, ld->operands[1], cbits, &kc)) {
                            xv = resolve_alias(ctx, ld->operands[0].u.val);
                            lo_raw = kc & cmask;
                        } else if (ld->op == PIR_OP_ADD && ld->operands[0].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, ld->operands[1], cbits, &kc)) {
                            xv = resolve_alias(ctx, ld->operands[0].u.val);
                            lo_raw = (UINT64_C(0) - kc) & cmask;
                        } else if (ld->op == PIR_OP_ADD && ld->operands[1].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, ld->operands[0], cbits, &kc)) {
                            xv = resolve_alias(ctx, ld->operands[1].u.val);
                            lo_raw = (UINT64_C(0) - kc) & cmask;
                        }
                        if (xv != PIR_INVALID_ID && xv < ctx->nvals) {
                            int64_t slo = pir_sext_bits(lo_raw, cbits);
                            int64_t shi = 0;
                            if (gvn_safe_add_i64(slo, (int64_t)umax, &shi) && shi <= smax) {
                                gvn_narrow_range(ctx, xv, cbits, slo, shi);
                            }
                        }
                    }
                }
            }
        } else {
            /* Variable unsigned compare: u_lo <_u u_hi or u_lo <=_u u_hi.
             * If u_hi is known non-negative [hlo, hhi] (hhi <= smax), then u_lo is also
             * non-negative and bounded above by hhi (-1 if strict). */
            int64_t llo = smin, lhi = smax, hlo = smin, hhi = smax;
            bool got_l = gvn_get_srange(ctx, u_lo_op, cbits, &llo, &lhi);
            bool got_h = gvn_get_srange(ctx, u_hi_op, cbits, &hlo, &hhi);
            if (u_lo_op.kind == PIR_OPER_VAL && got_h && hlo >= 0) {
                if (!is_strict) {
                    gvn_narrow_range(ctx, resolve_alias(ctx, u_lo_op.u.val), cbits, 0, hhi);
                } else if (hhi > 0) {
                    gvn_narrow_range(ctx, resolve_alias(ctx, u_lo_op.u.val), cbits, 0, hhi - 1);
                }
            }
            if (u_hi_op.kind == PIR_OPER_VAL && got_l && llo >= 0 && got_h && hlo >= 0) {
                if (!is_strict) {
                    gvn_narrow_range(ctx, resolve_alias(ctx, u_hi_op.u.val), cbits, llo, smax);
                } else if (llo < smax) {
                    gvn_narrow_range(ctx, resolve_alias(ctx, u_hi_op.u.val), cbits, llo + 1, smax);
                }
            }
            if (u_lo_op.kind == PIR_OPER_VAL && u_hi_op.kind == PIR_OPER_VAL) {
                PirValueId ulv = resolve_alias(ctx, u_lo_op.u.val);
                PirValueId uhv = resolve_alias(ctx, u_hi_op.u.val);
                gvn_push_sym_rel(ctx, ulv, uhv, cbits,
                                 is_strict ? GVN_REL_LT_U : GVN_REL_LE_U);
                if (is_strict) {
                    gvn_push_sym_diff(ctx, uhv, ulv, 1u, cbits, true);
                }
                uint64_t umax_w = pir_mask_bits(cbits);
                /* Relational-difference guard: q <_u/<=_u sub(n, C) with non-underflow proof. */
                if (uhv < ctx->fn->values.len) {
                    PirInstId hdid = ctx->fn->values.data[uhv].def_inst;
                    if (hdid != PIR_INVALID_ID) {
                        const PirInst *hd = &ctx->fn->insts.data[hdid];
                        uint64_t kc = 0u;
                        if ((hd->op == PIR_OP_SUB || (hd->op == PIR_OP_SUB_OVF_U && hd->results[0] == uhv)) &&
                            hd->operand_count == 2u && pir_scalar_int_bits(hd->ty) == cbits &&
                            hd->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, hd->operands[1], cbits, &kc) &&
                            kc > 0u && kc <= umax_w) {
                            int64_t nlo = 0, nhi = 0;
                            bool no_underflow =
                                ((hd->flags & (PIR_FLAG_UNSAFE_U | PIR_FLAG_TRAP_U)) != 0u) ||
                                (gvn_get_srange(ctx, hd->operands[0], cbits, &nlo, &nhi) &&
                                 nlo >= 0 && (uint64_t)nlo >= kc);
                            if (no_underflow) {
                                PirValueId nv = resolve_alias(ctx, hd->operands[0].u.val);
                                uint64_t gap = (is_strict && kc < umax_w) ? (kc + 1u) : kc;
                                gvn_push_sym_rel(ctx, ulv, nv, cbits, GVN_REL_LT_U);
                                gvn_push_sym_diff(ctx, nv, ulv, gap, cbits, true);
                            }
                        }
                    }
                }
                /* Relational-difference guard: add(q, C) <_u/<=_u n with non-overflow proof. */
                if (ulv < ctx->fn->values.len) {
                    PirInstId ldid = ctx->fn->values.data[ulv].def_inst;
                    if (ldid != PIR_INVALID_ID) {
                        const PirInst *ld = &ctx->fn->insts.data[ldid];
                        uint64_t kc = 0u;
                        PirOperand q_op;
                        bool ok_q = false;
                        if ((ld->op == PIR_OP_ADD || (ld->op == PIR_OP_ADD_OVF_U && ld->results[0] == ulv)) &&
                            ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == cbits) {
                            if (ld->operands[0].kind == PIR_OPER_VAL &&
                                get_int_const(ctx, ld->operands[1], cbits, &kc)) {
                                q_op = ld->operands[0];
                                ok_q = true;
                            } else if (ld->operands[1].kind == PIR_OPER_VAL &&
                                       get_int_const(ctx, ld->operands[0], cbits, &kc)) {
                                q_op = ld->operands[1];
                                ok_q = true;
                            }
                        }
                        if (ok_q && kc > 0u && kc <= umax_w) {
                            int64_t qlo = 0, qhi = 0;
                            bool no_overflow =
                                ((ld->flags & (PIR_FLAG_UNSAFE_U | PIR_FLAG_TRAP_U)) != 0u) ||
                                (gvn_get_srange(ctx, q_op, cbits, &qlo, &qhi) &&
                                 qlo >= 0 && (uint64_t)qhi <= umax_w - kc);
                            if (no_overflow) {
                                PirValueId qv = resolve_alias(ctx, q_op.u.val);
                                uint64_t gap = (is_strict && kc < umax_w) ? (kc + 1u) : kc;
                                gvn_push_sym_rel(ctx, qv, uhv, cbits, GVN_REL_LT_U);
                                gvn_push_sym_diff(ctx, uhv, qv, gap, cbits, true);
                            }
                        }
                    }
                }
            }
        }
        return;
    }
    if (op != PIR_OP_CMP_EQ && op != PIR_OP_CMP_NE &&
        op != PIR_OP_CMP_LT_S && op != PIR_OP_CMP_LE_S &&
        op != PIR_OP_CMP_GT_S && op != PIR_OP_CMP_GE_S) {
        return;
    }
    /* Record symbolic relations between SSA values for dominated BCE and compare folding. */
    if (d->operands[0].kind == PIR_OPER_VAL && d->operands[1].kind == PIR_OPER_VAL) {
        PirValueId lv = d->operands[0].u.val;
        PirValueId rv = d->operands[1].u.val;
        if (op == PIR_OP_CMP_EQ)        gvn_push_sym_rel(ctx, lv, rv, cbits, GVN_REL_EQ);
        else if (op == PIR_OP_CMP_NE)   gvn_push_sym_rel(ctx, lv, rv, cbits, GVN_REL_NE);
        else if (op == PIR_OP_CMP_LT_S) gvn_push_sym_rel(ctx, lv, rv, cbits, GVN_REL_LT_S);
        else if (op == PIR_OP_CMP_LE_S) gvn_push_sym_rel(ctx, lv, rv, cbits, GVN_REL_LE_S);
        else if (op == PIR_OP_CMP_GT_S) gvn_push_sym_rel(ctx, rv, lv, cbits, GVN_REL_LT_S);
        else if (op == PIR_OP_CMP_GE_S) gvn_push_sym_rel(ctx, rv, lv, cbits, GVN_REL_LE_S);

        /* Signed relational-difference inference for guards like `q < n - C` / `q + C < n`. */
        if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
            op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S) {
            bool is_strict = (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GT_S);
            PirValueId s_lo = resolve_alias(ctx, (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S) ? lv : rv);
            PirValueId s_hi = resolve_alias(ctx, (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S) ? rv : lv);
            if (is_strict) {
                gvn_push_sym_diff(ctx, s_hi, s_lo, 1u, cbits, false);
            }
            /* Pattern 1a: s_hi = sub(n, C) or add(n, -C) with signed non-underflow proof. */
            if (s_hi < ctx->fn->values.len) {
                PirInstId hdid = ctx->fn->values.data[s_hi].def_inst;
                if (hdid != PIR_INVALID_ID) {
                    const PirInst *hd = &ctx->fn->insts.data[hdid];
                    int64_t pos_c = 0;
                    PirOperand n_op;
                    bool ok_n = false;
                    if ((hd->op == PIR_OP_SUB || (hd->op == PIR_OP_SUB_OVF_S && hd->results[0] == s_hi)) &&
                        hd->operand_count == 2u && pir_scalar_int_bits(hd->ty) == cbits &&
                        hd->operands[0].kind == PIR_OPER_VAL) {
                        uint64_t kc = 0u;
                        if (get_int_const(ctx, hd->operands[1], cbits, &kc)) {
                            int64_t sc = pir_sext_bits(kc, cbits);
                            if (sc > 0 && sc <= smax) {
                                pos_c = sc;
                                n_op  = hd->operands[0];
                                ok_n  = true;
                            }
                        }
                    } else if ((hd->op == PIR_OP_ADD || (hd->op == PIR_OP_ADD_OVF_S && hd->results[0] == s_hi)) &&
                               hd->operand_count == 2u && pir_scalar_int_bits(hd->ty) == cbits) {
                        uint64_t kc = 0u;
                        PirOperand cand_n;
                        bool got_a = false;
                        if (hd->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, hd->operands[1], cbits, &kc)) {
                            cand_n = hd->operands[0];
                            got_a  = true;
                        } else if (hd->operands[1].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, hd->operands[0], cbits, &kc)) {
                            cand_n = hd->operands[1];
                            got_a  = true;
                        }
                        if (got_a) {
                            int64_t sc = pir_sext_bits(kc, cbits);
                            if (sc < 0 && sc > smin) {
                                pos_c = -sc;
                                n_op  = cand_n;
                                ok_n  = true;
                            }
                        }
                    }
                    if (ok_n) {
                        int64_t nlo = 0, nhi = 0, dlo = 0;
                        bool no_underflow =
                            ((hd->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_TRAP_S)) != 0u) ||
                            (gvn_get_srange(ctx, n_op, cbits, &nlo, &nhi) &&
                             gvn_safe_sub_i64(nlo, pos_c, &dlo) && dlo >= smin);
                        if (no_underflow) {
                            PirValueId nv = resolve_alias(ctx, n_op.u.val);
                            uint64_t gap = (is_strict && pos_c < smax)
                                           ? ((uint64_t)pos_c + 1u)
                                           : (uint64_t)pos_c;
                            gvn_push_sym_rel(ctx, s_lo, nv, cbits, GVN_REL_LT_S);
                            gvn_push_sym_diff(ctx, nv, s_lo, gap, cbits, false);
                        }
                    }
                }
            }
            /* Pattern 1b: s_lo = add(q, C) or sub(q, -C) with signed non-overflow proof. */
            if (s_lo < ctx->fn->values.len) {
                PirInstId ldid = ctx->fn->values.data[s_lo].def_inst;
                if (ldid != PIR_INVALID_ID) {
                    const PirInst *ld = &ctx->fn->insts.data[ldid];
                    int64_t pos_c = 0;
                    PirOperand q_op;
                    bool ok_q = false;
                    if ((ld->op == PIR_OP_ADD || (ld->op == PIR_OP_ADD_OVF_S && ld->results[0] == s_lo)) &&
                        ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == cbits) {
                        uint64_t kc = 0u;
                        PirOperand cand_q;
                        bool got_a = false;
                        if (ld->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, ld->operands[1], cbits, &kc)) {
                            cand_q = ld->operands[0];
                            got_a  = true;
                        } else if (ld->operands[1].kind == PIR_OPER_VAL &&
                                   get_int_const(ctx, ld->operands[0], cbits, &kc)) {
                            cand_q = ld->operands[1];
                            got_a  = true;
                        }
                        if (got_a) {
                            int64_t sc = pir_sext_bits(kc, cbits);
                            if (sc > 0 && sc <= smax) {
                                pos_c = sc;
                                q_op  = cand_q;
                                ok_q  = true;
                            }
                        }
                    } else if ((ld->op == PIR_OP_SUB || (ld->op == PIR_OP_SUB_OVF_S && ld->results[0] == s_lo)) &&
                               ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == cbits &&
                               ld->operands[0].kind == PIR_OPER_VAL) {
                        uint64_t kc = 0u;
                        if (get_int_const(ctx, ld->operands[1], cbits, &kc)) {
                            int64_t sc = pir_sext_bits(kc, cbits);
                            if (sc < 0 && sc > smin) {
                                pos_c = -sc;
                                q_op  = ld->operands[0];
                                ok_q  = true;
                            }
                        }
                    }
                    if (ok_q) {
                        int64_t qlo = 0, qhi = 0, shi = 0;
                        bool no_overflow =
                            ((ld->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_TRAP_S)) != 0u) ||
                            (gvn_get_srange(ctx, q_op, cbits, &qlo, &qhi) &&
                             gvn_safe_add_i64(qhi, pos_c, &shi) && shi <= smax);
                        if (no_overflow) {
                            PirValueId qv = resolve_alias(ctx, q_op.u.val);
                            uint64_t gap = (is_strict && pos_c < smax)
                                           ? ((uint64_t)pos_c + 1u)
                                           : (uint64_t)pos_c;
                            gvn_push_sym_rel(ctx, qv, s_hi, cbits, GVN_REL_LT_S);
                            gvn_push_sym_diff(ctx, s_hi, qv, gap, cbits, false);
                        }
                    }
                }
            }
        }
    } else if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        /* Recognize (a - b) == 0 -> a == b and (a - b) != 0 -> a != b. */
        uint64_t zc = 1u;
        PirValueId subv = PIR_INVALID_ID;
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], cbits, &zc) && zc == 0u) {
            subv = resolve_alias(ctx, d->operands[0].u.val);
        } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], cbits, &zc) && zc == 0u) {
            subv = resolve_alias(ctx, d->operands[1].u.val);
        }
        if (subv < ctx->fn->values.len) {
            PirInstId sdid = ctx->fn->values.data[subv].def_inst;
            if (sdid != PIR_INVALID_ID) {
                const PirInst *sd = &ctx->fn->insts.data[sdid];
                if ((sd->op == PIR_OP_SUB || (sd->op == PIR_OP_SUB_OVF_S && sd->results[0] == subv)) &&
                    sd->operand_count == 2u && pir_scalar_int_bits(sd->ty) == cbits &&
                    sd->operands[0].kind == PIR_OPER_VAL && sd->operands[1].kind == PIR_OPER_VAL) {
                    gvn_push_sym_rel(ctx, sd->operands[0].u.val, sd->operands[1].u.val, cbits,
                                     (op == PIR_OP_CMP_EQ) ? GVN_REL_EQ : GVN_REL_NE);
                }
            }
        }
    }
    int64_t alo = smin, ahi = smax, blo = smin, bhi = smax;
    gvn_get_srange(ctx, d->operands[0], cbits, &alo, &ahi);
    gvn_get_srange(ctx, d->operands[1], cbits, &blo, &bhi);
    if (d->operands[0].kind == PIR_OPER_VAL) {
        PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
        if (op == PIR_OP_CMP_EQ)        gvn_narrow_range(ctx, xv, cbits, blo, bhi);
        else if (op == PIR_OP_CMP_LT_S && bhi > smin) gvn_narrow_range(ctx, xv, cbits, smin, bhi - 1);
        else if (op == PIR_OP_CMP_LE_S) gvn_narrow_range(ctx, xv, cbits, smin, bhi);
        else if (op == PIR_OP_CMP_GT_S && blo < smax) gvn_narrow_range(ctx, xv, cbits, blo + 1, smax);
        else if (op == PIR_OP_CMP_GE_S) gvn_narrow_range(ctx, xv, cbits, blo, smax);
        else if (op == PIR_OP_CMP_NE && blo == bhi) {
            if (blo == alo && alo < smax) gvn_narrow_range(ctx, xv, cbits, alo + 1, ahi);
            else if (blo == ahi && ahi > smin) gvn_narrow_range(ctx, xv, cbits, alo, ahi - 1);
        }
    }
    if (d->operands[1].kind == PIR_OPER_VAL) {
        PirValueId yv = resolve_alias(ctx, d->operands[1].u.val);
        if (op == PIR_OP_CMP_EQ)        gvn_narrow_range(ctx, yv, cbits, alo, ahi);
        else if (op == PIR_OP_CMP_GT_S && ahi > smin) gvn_narrow_range(ctx, yv, cbits, smin, ahi - 1);
        else if (op == PIR_OP_CMP_GE_S) gvn_narrow_range(ctx, yv, cbits, smin, ahi);
        else if (op == PIR_OP_CMP_LT_S && alo < smax) gvn_narrow_range(ctx, yv, cbits, alo + 1, smax);
        else if (op == PIR_OP_CMP_LE_S) gvn_narrow_range(ctx, yv, cbits, alo, smax);
        else if (op == PIR_OP_CMP_NE && alo == ahi) {
            if (alo == blo && blo < smax) gvn_narrow_range(ctx, yv, cbits, blo + 1, bhi);
            else if (alo == bhi && bhi > smin) gvn_narrow_range(ctx, yv, cbits, blo, bhi - 1);
        }
    }
}

/* Never inject a constant materialization on a critical edge (multi-target branch into a
 * multi-predecessor merge) unless it actually collapses the target PHI (all other incoming
 * edges already supply the same constant, undef, or self-param). Otherwise keeping the live
 * register preserves copy coalescing and switch tail-duplication (e.g. luaV_execute). */
static bool gvn_edge_const_rewrite_ok(GvnCtx *ctx, PirBlockId pred_b,
                                      const PirInst *term, PirBlockId tgt,
                                      uint32_t param_idx, uint32_t bits, uint64_t kval) {
    if (!ctx->cfg || tgt >= ctx->fn->blocks.len) return false;
    uint32_t nt = pir_inst_target_count(term);
    if (nt <= 1u || ctx->cfg->preds[tgt].len <= 1u) return true;
    const PirBlock *t_blk = &ctx->fn->blocks.data[tgt];
    if (param_idx >= t_blk->params.len) return false;
    PirValueId self_p = t_blk->params.data[param_idx];
    uint64_t mask = pir_mask_bits(bits);
    uint64_t want = kval & mask;
    for (uint32_t pi = 0u; pi < ctx->cfg->preds[tgt].len; ++pi) {
        PirBlockId pb = ctx->cfg->preds[tgt].data[pi];
        if (pb >= ctx->fn->blocks.len || !ctx->cfg->reachable[pb]) continue;
        const PirBlock *pblk = &ctx->fn->blocks.data[pb];
        if (pblk->insts.len == 0u) return false;
        const PirInst *pterm = &ctx->fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t pnt = pir_inst_target_count(pterm);
        for (uint32_t ti = 0u; ti < pnt; ++ti) {
            const PirBranchTarget *pbt = pir_inst_target_const(pterm, ti);
            if (!pbt || pbt->target != tgt) continue;
            if (pb == pred_b && pterm == term &&
                pbt->arg_count > param_idx && pbt->args[param_idx].kind == PIR_OPER_VAL) {
                continue;
            }
            if (param_idx >= pbt->arg_count) return false;
            PirOperand op = pbt->args[param_idx];
            if (op.kind == PIR_OPER_UNDEF) continue;
            if (op.kind == PIR_OPER_VAL && resolve_alias(ctx, op.u.val) == self_p) continue;
            uint64_t okv = 0u;
            if (get_int_const(ctx, op, bits, &okv) && (okv & mask) == want) continue;
            return false;
        }
    }
    return true;
}

static void gvn_rewrite_edge_val_to_const(GvnCtx *ctx, PirBlockId pred_b, const PirInst *term,
                                          PirBranchTarget *bt,
                                          PirValueId xv, PirType xty, uint32_t bits,
                                          uint64_t kval, PirOperand src_const_op) {
    if (!bt || bt->arg_count == 0u || bt->target >= ctx->fn->blocks.len) return;
    if (xv >= ctx->nvals) return;
    PirInstId xdid = ctx->fn->values.data[xv].def_inst;
    if (xdid != PIR_INVALID_ID && ctx->fn->insts.data[xdid].op == PIR_OP_CONST) return;

    int64_t sk = pir_sext_bits(kval, bits);
    PirOperand rep;
    bool have_rep = false;
    if (sk >= -32768 && sk <= 65535) {
        rep = make_canon_imm(kval, bits, xty);
        have_rep = true;
    } else if (src_const_op.kind == PIR_OPER_VAL) {
        PirValueId ov = resolve_alias(ctx, src_const_op.u.val);
        if (ov != xv && ov < ctx->nvals && pir_type_eq(ctx->fn->values.data[ov].type, xty)) {
            rep = pir_op_val(ov, xty);
            have_rep = true;
        }
    } else if (src_const_op.kind == PIR_OPER_IMM_INT) {
        rep = make_canon_imm(kval, bits, xty);
        have_rep = true;
    }
    if (!have_rep) return;

    const PirBlock *t_blk = &ctx->fn->blocks.data[bt->target];
    for (uint32_t k = 0u; k < bt->arg_count && k < t_blk->params.len; ++k) {
        if (bt->args[k].kind != PIR_OPER_VAL) continue;
        if (resolve_alias(ctx, bt->args[k].u.val) != xv) continue;
        if (!pir_type_eq(ctx->fn->values.data[t_blk->params.data[k]].type, xty)) continue;
        if (!gvn_edge_const_rewrite_ok(ctx, pred_b, term, bt->target, k, bits, kval)) continue;
        bt->args[k] = rep;
        ctx->changed = true;
    }

    /* Unwrap injective sext/zext so narrower source args on the same edge fold too. */
    if (xdid != PIR_INVALID_ID) {
        const PirInst *xd = &ctx->fn->insts.data[xdid];
        if ((xd->op == PIR_OP_SEXT || xd->op == PIR_OP_ZEXT) &&
            xd->operand_count == 1u && xd->operands[0].kind == PIR_OPER_VAL) {
            PirValueId iv = resolve_alias(ctx, xd->operands[0].u.val);
            if (iv < ctx->nvals) {
                PirType ity = ctx->fn->values.data[iv].type;
                uint32_t ibits = pir_scalar_int_bits(ity);
                if (ibits > 0u && ibits < bits) {
                    bool fits = (xd->op == PIR_OP_SEXT)
                        ? (sk >= gvn_smin(ibits) && sk <= gvn_smax(ibits))
                        : ((kval & pir_mask_bits(bits)) <= pir_mask_bits(ibits));
                    if (fits) {
                        uint64_t im = kval & pir_mask_bits(ibits);
                        PirOperand irep = make_canon_imm(im, ibits, ity);
                        gvn_rewrite_edge_val_to_const(ctx, pred_b, term, bt, iv, ity, ibits, im, irep);
                    }
                }
            }
        }
    }
}

static void gvn_prop_br_edge_cond(GvnCtx *ctx, PirBlockId pred_b, PirInst *term,
                                  PirOperand cond_op, uint32_t side, bool is_true, int depth) {
    if (depth > 4 || cond_op.kind != PIR_OPER_VAL) return;
    PirValueId cv = resolve_alias(ctx, cond_op.u.val);
    if (cv >= ctx->nvals) return;
    PirBranchTarget *bt = &term->targets[side];
    if (bt->arg_count == 0u || bt->target >= ctx->fn->blocks.len) return;

    PirType cty = ctx->fn->values.data[cv].type;
    uint32_t cbits = pir_scalar_int_bits(cty);
    if (cbits > 0u && cbits <= 64u) {
        if (!is_true) {
            gvn_rewrite_edge_val_to_const(ctx, pred_b, term, bt, cv, cty, cbits, 0u,
                                          make_canon_imm(0u, cbits, cty));
        } else if (((~gvn_known_zero_bits_op(ctx, pir_op_val(cv, cty), cbits, 0)) &
                    pir_mask_bits(cbits)) <= 1u) {
            gvn_rewrite_edge_val_to_const(ctx, pred_b, term, bt, cv, cty, cbits, 1u,
                                          make_canon_imm(1u, cbits, cty));
        }
    }

    PirInstId did = ctx->fn->values.data[cv].def_inst;
    if (did == PIR_INVALID_ID) return;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op == PIR_OP_AND && is_true && d->operand_count == 2u) {
        gvn_prop_br_edge_cond(ctx, pred_b, term, d->operands[0], side, true, depth + 1);
        gvn_prop_br_edge_cond(ctx, pred_b, term, d->operands[1], side, true, depth + 1);
        return;
    }
    if (d->op == PIR_OP_OR && !is_true && d->operand_count == 2u) {
        gvn_prop_br_edge_cond(ctx, pred_b, term, d->operands[0], side, false, depth + 1);
        gvn_prop_br_edge_cond(ctx, pred_b, term, d->operands[1], side, false, depth + 1);
        return;
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
        gvn_prop_br_edge_cond(ctx, pred_b, term, d->operands[0], side, is_true, depth + 1);
        return;
    }
    if (d->op == PIR_OP_XOR && d->operand_count == 2u && cbits > 0u && cbits <= 64u) {
        uint64_t xc = 0u;
        PirOperand other;
        bool ok = false;
        if (get_int_const(ctx, d->operands[1], cbits, &xc) && xc == 1u) {
            other = d->operands[0];
            ok = true;
        } else if (get_int_const(ctx, d->operands[0], cbits, &xc) && xc == 1u) {
            other = d->operands[1];
            ok = true;
        }
        if (ok && other.kind == PIR_OPER_VAL) {
            uint64_t hi_mask = pir_mask_bits(cbits) & ~UINT64_C(1);
            if ((gvn_known_zero_bits_op(ctx, other, cbits, 0) & hi_mask) == hi_mask) {
                gvn_prop_br_edge_cond(ctx, pred_b, term, other, side, !is_true, depth + 1);
            }
        }
        return;
    }
    if (d->operand_count != 2u || (d->op != PIR_OP_CMP_EQ && d->op != PIR_OP_CMP_NE)) return;
    bool proves_eq = (d->op == PIR_OP_CMP_EQ) ? is_true : !is_true;
    if (!proves_eq) return;

    uint32_t bits = pir_scalar_int_bits(d->ty);
    if (bits > 0u && bits <= 64u) {
        uint64_t kval = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], bits, &kval)) {
            gvn_rewrite_edge_val_to_const(ctx, pred_b, term, bt, resolve_alias(ctx, d->operands[0].u.val),
                                          d->ty, bits, kval, d->operands[1]);
        } else if (d->operands[1].kind == PIR_OPER_VAL &&
                   get_int_const(ctx, d->operands[0], bits, &kval)) {
            gvn_rewrite_edge_val_to_const(ctx, pred_b, term, bt, resolve_alias(ctx, d->operands[1].u.val),
                                          d->ty, bits, kval, d->operands[0]);
        } else if (d->operands[0].kind == PIR_OPER_VAL && d->operands[1].kind == PIR_OPER_VAL) {
            PirValueId va = resolve_alias(ctx, d->operands[0].u.val);
            PirValueId vb = resolve_alias(ctx, d->operands[1].u.val);
            if (va != vb && va < ctx->nvals && vb < ctx->nvals &&
                pir_type_eq(ctx->fn->values.data[va].type, ctx->fn->values.data[vb].type)) {
                const PirBlock *t_blk = &ctx->fn->blocks.data[bt->target];
                if (term->targets[0].target == term->targets[1].target) {
                    const PirBranchTarget *obt = &term->targets[1u - side];
                    for (uint32_t k = 0u; k < bt->arg_count && k < obt->arg_count &&
                                          k < t_blk->params.len; ++k) {
                        if (bt->args[k].kind != PIR_OPER_VAL || obt->args[k].kind != PIR_OPER_VAL) {
                            continue;
                        }
                        PirValueId av = resolve_alias(ctx, bt->args[k].u.val);
                        PirValueId ov = resolve_alias(ctx, obt->args[k].u.val);
                        if ((av == va && ov == vb) || (av == vb && ov == va)) {
                            bt->args[k] = pir_op_val(ov, d->ty);
                            ctx->changed = true;
                        }
                    }
                }
            }
        }
    }
}

static void gvn_propagate_term_edge_args(GvnCtx *ctx, PirBlockId pred_b, PirInst *term) {
    uint32_t nt = pir_inst_target_count(term);
    if (nt == 0u) return;
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        PirBranchTarget *bt = pir_inst_target(term, ti);
        if (!bt || bt->arg_count == 0u || bt->target >= ctx->fn->blocks.len) continue;
        const PirBlock *t_blk = &ctx->fn->blocks.data[bt->target];
        for (uint32_t k = 0u; k < bt->arg_count && k < t_blk->params.len; ++k) {
            if (bt->args[k].kind != PIR_OPER_VAL) continue;
            PirValueId orig_v = bt->args[k].u.val;
            PirValueId rv     = resolve_alias(ctx, orig_v);
            if (rv != orig_v) {
                bt->args[k].u.val = rv;
                ctx->changed = true;
            }
            if (rv >= ctx->nvals) continue;
            PirType vty = ctx->fn->values.data[rv].type;
            uint32_t vbits = pir_scalar_int_bits(vty);
            if (vbits == 0u || vbits > 64u) continue;
            if (!pir_type_eq(ctx->fn->values.data[t_blk->params.data[k]].type, vty)) continue;
            PirInstId rdid = ctx->fn->values.data[rv].def_inst;
            if (rdid != PIR_INVALID_ID && ctx->fn->insts.data[rdid].op == PIR_OP_CONST) continue;
            if (ctx->ranges && ctx->ranges[rv].valid &&
                ctx->ranges[rv].bits == vbits && ctx->ranges[rv].slo == ctx->ranges[rv].shi) {
                int64_t sv = ctx->ranges[rv].slo;
                if (sv >= -32768 && sv <= 65535) {
                    uint64_t kv = (uint64_t)sv & pir_mask_bits(vbits);
                    if (gvn_edge_const_rewrite_ok(ctx, pred_b, term, bt->target, k, vbits, kv)) {
                        bt->args[k] = make_canon_imm(kv, vbits, vty);
                        ctx->changed = true;
                    }
                }
            }
        }
    }
    if (term->op == PIR_OP_BR && term->operand_count >= 1u) {
        gvn_prop_br_edge_cond(ctx, pred_b, term, term->operands[0], 0u, true, 0);
        gvn_prop_br_edge_cond(ctx, pred_b, term, term->operands[0], 1u, false, 0);
    }
}

static void gvn_apply_dom_branch_facts(GvnCtx *ctx, PirBlockId b) {
    PirBlockId idom = ctx->dom->idom[b];
    if (idom == PIR_INVALID_ID || idom == b) return;
    const PirBlockIdVec *preds = &ctx->cfg->preds[b];
    if (preds->len == 0u) return;
    bool saw_idom = false;
    for (uint32_t i = 0u; i < preds->len; ++i) {
        PirBlockId p = preds->data[i];
        if (p == idom) saw_idom = true;
        else if (!pir_dom_dominates(ctx->dom, b, p)) return;
    }
    if (!saw_idom) return;
    const PirBlock *ib = &ctx->fn->blocks.data[idom];
    if (ib->insts.len == 0u) return;
    const PirInst *term = &ctx->fn->insts.data[ib->insts.data[ib->insts.len - 1u]];
    if (term->op != PIR_OP_BR || term->operand_count < 1u) return;
    if (term->targets[0].target == term->targets[1].target) return;
    if (term->targets[0].target == b)      gvn_apply_cond_fact(ctx, term->operands[0], true, 0);
    else if (term->targets[1].target == b) gvn_apply_cond_fact(ctx, term->operands[0], false, 0);
}

static bool gvn_is_unique_loop_body_target(const GvnCtx *ctx, PirBlockId b,
                                           PirBlockId tgt, PirBlockId p_back) {
    if (tgt == b) return p_back == b;
    /* `tgt` must lie strictly inside `b`'s dominated subgraph and dominate `p_back`,
     * and every entry into `tgt` from outside `tgt`'s dominated subgraph must come
     * from `b` (preventing exit edges to enclosing dominators or diamonds from leaking). */
    if (!pir_dom_dominates(ctx->dom, b, tgt) || !pir_dom_dominates(ctx->dom, tgt, p_back)) {
        return false;
    }
    const PirBlockIdVec *tpreds = &ctx->cfg->preds[tgt];
    for (uint32_t i = 0u; i < tpreds->len; ++i) {
        PirBlockId q = tpreds->data[i];
        if (q != b && !pir_dom_dominates(ctx->dom, tgt, q)) {
            return false;
        }
    }
    return true;
}

static bool gvn_get_const_any(const GvnCtx *ctx, PirOperand op, uint32_t bits, uint64_t *out) {
    if (get_int_const(ctx, op, bits, out)) return true;
    uint64_t raw = 0u;
    if (pir_op_const_int(ctx->fn, op, &raw)) {
        *out = raw & pir_mask_bits(bits);
        return true;
    }
    return false;
}

static bool gvn_is_ada_mod_select(GvnCtx *ctx, const PirInst *sel, uint32_t bits,
                                  int64_t *mod_k_out) {
    if (!sel || sel->op != PIR_OP_SELECT || sel->operand_count != 3u) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL ||
        sel->operands[1].kind != PIR_OPER_VAL ||
        sel->operands[2].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId rv = resolve_alias(ctx, sel->operands[2].u.val);
    PirValueId tv = resolve_alias(ctx, sel->operands[1].u.val);
    PirValueId cv = resolve_alias(ctx, sel->operands[0].u.val);
    if (rv >= ctx->fn->values.len || tv >= ctx->fn->values.len || cv >= ctx->fn->values.len) {
        return false;
    }
    PirInstId tdid = ctx->fn->values.data[tv].def_inst;
    PirInstId cdid = ctx->fn->values.data[cv].def_inst;
    if (tdid == PIR_INVALID_ID || cdid == PIR_INVALID_ID) return false;
    const PirInst *td = &ctx->fn->insts.data[tdid];
    if (td->op != PIR_OP_ADD || td->operand_count != 2u ||
        pir_scalar_int_bits(td->ty) != bits) {
        return false;
    }
    uint64_t ku = 0u;
    if (td->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, td->operands[0].u.val) == rv &&
        gvn_get_const_any(ctx, td->operands[1], bits, &ku)) {
        /* ok */
    } else if (td->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, td->operands[1].u.val) == rv &&
               gvn_get_const_any(ctx, td->operands[0], bits, &ku)) {
        /* ok */
    } else {
        return false;
    }
    int64_t sk = pir_sext_bits(ku, bits);
    if (sk <= 0) return false;

    /* Verify cond implies rv < 0 (either cmp_lt_s(rv, 0) / cmp_gt_s(0, rv), or
     * and(cmp_ne(rv, 0), lt0), or Ada's unsimplified xor(cmp_lt_s(rv, 0), cmp_lt_s(K, 0)) with K > 0). */
    const PirInst *cd = &ctx->fn->insts.data[cdid];
    bool cond_is_and = (cd->op == PIR_OP_AND);
    const PirInst *cmps[2] = { cd, NULL };
    uint32_t ncmp = 1u;
    if (cond_is_and) {
        if (cd->operand_count != 2u) return false;
        ncmp = 0u;
        for (uint32_t i = 0u; i < 2u; ++i) {
            if (cd->operands[i].kind == PIR_OPER_VAL) {
                PirValueId av = resolve_alias(ctx, cd->operands[i].u.val);
                if (av < ctx->fn->values.len && ctx->fn->values.data[av].def_inst != PIR_INVALID_ID) {
                    cmps[ncmp++] = &ctx->fn->insts.data[ctx->fn->values.data[av].def_inst];
                }
            }
        }
        if (ncmp != 2u) return false;
    }
    uint32_t neg_idx = UINT32_MAX;
    for (uint32_t i = 0u; i < ncmp; ++i) {
        const PirInst *ci = cmps[i];
        if (!ci || ci->operand_count != 2u) continue;
        if (ci->op == PIR_OP_XOR) {
            /* Unwrap xor(cmp_lt_s(rv, 0), cmp_lt_s(K, 0)) where K >= 0 evaluates cmp_lt_s(K, 0) to 0. */
            const PirInst *unwrapped = NULL;
            for (uint32_t side = 0u; side < 2u; ++side) {
                if (ci->operands[side].kind != PIR_OPER_VAL ||
                    ci->operands[1u - side].kind != PIR_OPER_VAL) {
                    continue;
                }
                PirValueId zside = resolve_alias(ctx, ci->operands[side].u.val);
                PirValueId oside = resolve_alias(ctx, ci->operands[1u - side].u.val);
                if (zside >= ctx->fn->values.len || oside >= ctx->fn->values.len) continue;
                PirInstId zdid = ctx->fn->values.data[zside].def_inst;
                PirInstId odid = ctx->fn->values.data[oside].def_inst;
                if (zdid == PIR_INVALID_ID || odid == PIR_INVALID_ID) continue;
                const PirInst *zd = &ctx->fn->insts.data[zdid];
                uint64_t kv_z = 0u, zc_z = 0u;
                if (zd->op == PIR_OP_CMP_LT_S && zd->operand_count == 2u &&
                    pir_scalar_int_bits(zd->ty) == bits &&
                    gvn_get_const_any(ctx, zd->operands[0], bits, &kv_z) &&
                    gvn_get_const_any(ctx, zd->operands[1], bits, &zc_z) &&
                    zc_z == 0u && pir_sext_bits(kv_z, bits) >= 0) {
                    unwrapped = &ctx->fn->insts.data[odid];
                    break;
                }
            }
            if (!unwrapped) continue;
            ci = unwrapped;
            if (ci->operand_count != 2u) continue;
        }
        if (pir_scalar_int_bits(ci->ty) != bits) continue;
        uint64_t zc = 0u;
        if (ci->op == PIR_OP_CMP_LT_S && ci->operands[0].kind == PIR_OPER_VAL &&
            resolve_alias(ctx, ci->operands[0].u.val) == rv &&
            gvn_get_const_any(ctx, ci->operands[1], bits, &zc) && zc == 0u) {
            neg_idx = i;
            break;
        }
        if (ci->op == PIR_OP_CMP_GT_S && ci->operands[1].kind == PIR_OPER_VAL &&
            resolve_alias(ctx, ci->operands[1].u.val) == rv &&
            gvn_get_const_any(ctx, ci->operands[0], bits, &zc) && zc == 0u) {
            neg_idx = i;
            break;
        }
    }
    if (neg_idx == UINT32_MAX) return false;
    if (cond_is_and) {
        /* For AND(other, rv < 0), require `other` to be proven true whenever rv < 0
         * (specifically cmp_ne(rv, 0) or cmp_ne(0, rv)). */
        const PirInst *other = cmps[1u - neg_idx];
        uint64_t zc = 0u;
        bool other_ok = (other && other->op == PIR_OP_CMP_NE && other->operand_count == 2u &&
                         pir_scalar_int_bits(other->ty) == bits) &&
                        ((other->operands[0].kind == PIR_OPER_VAL &&
                          resolve_alias(ctx, other->operands[0].u.val) == rv &&
                          gvn_get_const_any(ctx, other->operands[1], bits, &zc) && zc == 0u) ||
                         (other->operands[1].kind == PIR_OPER_VAL &&
                          resolve_alias(ctx, other->operands[1].u.val) == rv &&
                          gvn_get_const_any(ctx, other->operands[0], bits, &zc) && zc == 0u));
        if (!other_ok) return false;
    }

    /* Verify rv is bounded in [-(sk - 1), sk - 1] either by rem_s(_, sk) or known range. */
    int64_t rlo = 0, rhi = 0;
    bool rv_bounded = false;
    if (gvn_get_srange(ctx, pir_op_val(rv, sel->ty), bits, &rlo, &rhi) &&
        rlo >= -(sk - 1) && rhi <= sk - 1) {
        rv_bounded = true;
    } else {
        PirInstId rdid = ctx->fn->values.data[rv].def_inst;
        if (rdid != PIR_INVALID_ID) {
            const PirInst *rd = &ctx->fn->insts.data[rdid];
            uint64_t rku = 0u;
            if (rd->op == PIR_OP_REM_S && rd->operand_count == 2u &&
                pir_scalar_int_bits(rd->ty) == bits &&
                gvn_get_const_any(ctx, rd->operands[1], bits, &rku) &&
                pir_sext_bits(rku, bits) == sk) {
                rv_bounded = true;
            }
        }
    }
    if (!rv_bounded) return false;
    *mod_k_out = sk;
    return true;
}

/* Tighten a select arm's range [lo, hi] using a signed/unsigned comparison condition `cond`.
 * Handles min/max/clamp patterns (e.g. select(x < Lo, Lo, x) -> [Lo, hi]) and shifted arms
 * (e.g. select(pos >_u 255, pos - 255, 0) -> [0, pos_hi - 255]). */
static bool gvn_refine_select_arm(GvnCtx *ctx, const PirInst *cmp, bool is_true_arm,
                                  PirOperand arm, uint32_t bits,
                                  int64_t *lo_io, int64_t *hi_io) {
    if (!cmp || cmp->operand_count != 2u || pir_scalar_int_bits(cmp->ty) != bits) return false;
    if (arm.kind != PIR_OPER_VAL) return false;
    PirValueId av = resolve_alias(ctx, arm.u.val);
    PirOpcode op = cmp->op;
    bool is_signed_cmp   = (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
                            op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S);
    bool is_unsigned_cmp = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                            op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U);
    bool is_eq_cmp       = (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE);
    if (!is_signed_cmp && !is_unsigned_cmp && !is_eq_cmp) return false;

    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    PirValueId target_v = av;
    int64_t arm_delta = 0;
    bool shifted_arm = false;
    uint64_t kc = 0u;
    bool swapped = false;
    bool matched_cmp = false;

    for (int attempt = 0; attempt < 2 && !matched_cmp; ++attempt) {
        if (attempt == 1) {
            if (av >= ctx->fn->values.len) break;
            PirInstId adid = ctx->fn->values.data[av].def_inst;
            if (adid == PIR_INVALID_ID) break;
            const PirInst *ad = &ctx->fn->insts.data[adid];
            if ((ad->op != PIR_OP_ADD && ad->op != PIR_OP_SUB) || ad->operand_count != 2u ||
                pir_scalar_int_bits(ad->ty) != bits || has_trap_ovf_flag(ad->flags)) {
                break;
            }
            uint64_t ac = 0u;
            if (ad->operands[0].kind == PIR_OPER_VAL && gvn_get_const_any(ctx, ad->operands[1], bits, &ac)) {
                int64_t sd = pir_sext_bits(ac, bits);
                if (ad->op == PIR_OP_SUB) {
                    if (sd == INT64_MIN) break;
                    sd = -sd;
                }
                target_v    = resolve_alias(ctx, ad->operands[0].u.val);
                arm_delta   = sd;
                shifted_arm = true;
            } else if (ad->op == PIR_OP_ADD && ad->operands[1].kind == PIR_OPER_VAL &&
                       gvn_get_const_any(ctx, ad->operands[0], bits, &ac)) {
                target_v    = resolve_alias(ctx, ad->operands[1].u.val);
                arm_delta   = pir_sext_bits(ac, bits);
                shifted_arm = true;
            } else {
                break;
            }
        }
        if (cmp->operands[0].kind == PIR_OPER_VAL &&
            resolve_alias(ctx, cmp->operands[0].u.val) == target_v &&
            gvn_get_const_any(ctx, cmp->operands[1], bits, &kc)) {
            swapped     = false;
            matched_cmp = true;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                   resolve_alias(ctx, cmp->operands[1].u.val) == target_v &&
                   gvn_get_const_any(ctx, cmp->operands[0], bits, &kc)) {
            swapped     = true;
            matched_cmp = true;
        }
    }
    if (!matched_cmp) return false;
    if (swapped && !pir_cmp_swap(op, &op)) return false;
    if (!is_true_arm && !pir_cmp_invert(op, &op)) return false;

    int64_t blo = smin, bhi = smax;
    if (is_signed_cmp) {
        int64_t k = pir_sext_bits(kc, bits);
        if (op == PIR_OP_CMP_LT_S)      bhi = (k > smin) ? k - 1 : smin;
        else if (op == PIR_OP_CMP_LE_S) bhi = k;
        else if (op == PIR_OP_CMP_GT_S) blo = (k < smax) ? k + 1 : smax;
        else if (op == PIR_OP_CMP_GE_S) blo = k;
    } else if (is_eq_cmp) {
        int64_t k = pir_sext_bits(kc, bits);
        if (op == PIR_OP_CMP_EQ) {
            blo = k;
            bhi = k;
        } else { /* PIR_OP_CMP_NE endpoint tightening */
            int64_t tlo = smin, thi = smax;
            gvn_get_srange(ctx, pir_op_val(target_v, cmp->ty), bits, &tlo, &thi);
            if (!shifted_arm) {
                if (*lo_io > tlo) tlo = *lo_io;
                if (*hi_io < thi) thi = *hi_io;
            }
            if (k == tlo && tlo < thi) {
                blo = tlo + 1;
                bhi = thi;
            } else if (k == thi && thi > tlo) {
                blo = tlo;
                bhi = thi - 1;
            } else {
                return false;
            }
        }
    } else {
        if (kc > (uint64_t)smax) return false;
        int64_t k = (int64_t)kc;
        int64_t tlo = smin, thi = smax;
        bool target_nn = gvn_get_srange(ctx, pir_op_val(target_v, cmp->ty), bits, &tlo, &thi) && tlo >= 0;
        if (op == PIR_OP_CMP_LT_U) {
            if (k == 0) return false;
            blo = 0; bhi = k - 1;
        } else if (op == PIR_OP_CMP_LE_U) {
            blo = 0; bhi = k;
        } else if (op == PIR_OP_CMP_GT_U && target_nn) {
            blo = (k < smax) ? k + 1 : smax;
            bhi = thi;
        } else if (op == PIR_OP_CMP_GE_U && target_nn) {
            blo = k;
            bhi = thi;
        } else {
            return false;
        }
    }

    if (shifted_arm) {
        int64_t xlo = smin, xhi = smax;
        gvn_get_srange(ctx, pir_op_val(target_v, cmp->ty), bits, &xlo, &xhi);
        if (blo > xlo) xlo = blo;
        if (bhi < xhi) xhi = bhi;
        if (xlo > xhi) return false;
        int64_t slo = 0, shi = 0;
        if (!gvn_safe_add_i64(xlo, arm_delta, &slo) ||
            !gvn_safe_add_i64(xhi, arm_delta, &shi) ||
            slo < smin || shi > smax) {
            return false;
        }
        blo = slo;
        bhi = shi;
    }

    bool changed = false;
    if (blo > *lo_io) { *lo_io = blo; changed = true; }
    if (bhi < *hi_io) { *hi_io = bhi; changed = true; }
    return changed;
}

static bool gvn_static_val_range(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                 int64_t *lo_out, int64_t *hi_out, int depth);

/* Evaluate an operand's signed interval [lo, hi] under a stack of active comparison guards,
 * recursively descending into nested SELECT ops (e.g. Clamp(V, Lo, Hi) lowered to
 * select(V < Lo, Lo, select(V > Hi, Hi, V))). */
static bool gvn_eval_select_arm_guarded(GvnCtx *ctx, PirOperand arm, uint32_t bits,
                                        const PirInst **cmps, const bool *trues,
                                        uint32_t nguards, bool use_ctx_ranges,
                                        int64_t *lo_out, int64_t *hi_out, int depth) {
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    int64_t lo = smin, hi = smax;
    bool has = use_ctx_ranges
               ? gvn_get_srange(ctx, arm, bits, &lo, &hi)
               : gvn_static_val_range(ctx, arm, bits, &lo, &hi, depth + 1);
    for (uint32_t g = 0u; g < nguards; ++g) {
        if (cmps[g] && gvn_refine_select_arm(ctx, cmps[g], trues[g], arm, bits, &lo, &hi)) {
            has = true;
        }
    }
    if (depth < 3 && nguards < 4u && arm.kind == PIR_OPER_VAL) {
        PirValueId av = resolve_alias(ctx, arm.u.val);
        if (av < ctx->fn->values.len && ctx->fn->values.data[av].def_inst != PIR_INVALID_ID) {
            const PirInst *sd = &ctx->fn->insts.data[ctx->fn->values.data[av].def_inst];
            if (sd->op == PIR_OP_SELECT && sd->operand_count == 3u &&
                pir_scalar_int_bits(sd->ty) == bits) {
                int64_t mod_k = 0;
                if (gvn_is_ada_mod_select(ctx, sd, bits, &mod_k)) {
                    if (0 > lo) lo = 0;
                    if (mod_k - 1 < hi) hi = mod_k - 1;
                    has = true;
                } else {
                    const PirInst *scmp = NULL;
                    if (sd->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId cv = resolve_alias(ctx, sd->operands[0].u.val);
                        if (cv < ctx->fn->values.len && ctx->fn->values.data[cv].def_inst != PIR_INVALID_ID) {
                            scmp = &ctx->fn->insts.data[ctx->fn->values.data[cv].def_inst];
                        }
                    }
                    const PirInst *ncmps[4];
                    bool ntrues[4];
                    for (uint32_t g = 0u; g < nguards; ++g) {
                        ncmps[g]  = cmps[g];
                        ntrues[g] = trues[g];
                    }
                    uint32_t ncnt = nguards;
                    if (scmp) {
                        ncmps[ncnt++] = scmp;
                    }
                    int64_t tlo = smin, thi = smax, flo = smin, fhi = smax;
                    if (scmp) ntrues[nguards] = true;
                    bool ht = gvn_eval_select_arm_guarded(ctx, sd->operands[1], bits,
                                                          ncmps, ntrues, ncnt,
                                                          use_ctx_ranges, &tlo, &thi, depth + 1);
                    if (scmp) ntrues[nguards] = false;
                    bool hf = gvn_eval_select_arm_guarded(ctx, sd->operands[2], bits,
                                                          ncmps, ntrues, ncnt,
                                                          use_ctx_ranges, &flo, &fhi, depth + 1);
                    if (ht && hf) {
                        int64_t rlo = (tlo < flo) ? tlo : flo;
                        int64_t rhi = (thi > fhi) ? thi : fhi;
                        if (rlo <= rhi) {
                            if (rlo > lo) lo = rlo;
                            if (rhi < hi) hi = rhi;
                            has = true;
                        }
                    }
                }
            }
        }
    }
    if (has && lo <= hi) {
        *lo_out = lo;
        *hi_out = hi;
        return true;
    }
    return false;
}

static bool gvn_eval_select_range(GvnCtx *ctx, const PirInst *sel, uint32_t bits,
                                  bool use_ctx_ranges, int64_t *lo_out, int64_t *hi_out,
                                  int depth) {
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    int64_t mod_k = 0;
    if (gvn_is_ada_mod_select(ctx, sel, bits, &mod_k)) {
        *lo_out = 0;
        *hi_out = mod_k - 1;
        return true;
    }
    const PirInst *cmp = NULL;
    if (sel->operands[0].kind == PIR_OPER_VAL) {
        PirValueId cv = resolve_alias(ctx, sel->operands[0].u.val);
        if (cv < ctx->fn->values.len && ctx->fn->values.data[cv].def_inst != PIR_INVALID_ID) {
            cmp = &ctx->fn->insts.data[ctx->fn->values.data[cv].def_inst];
        }
    }
    const PirInst *cmps[1] = { cmp };
    bool t_true[1]  = { true };
    bool t_false[1] = { false };
    uint32_t ng = cmp ? 1u : 0u;
    int64_t tlo = smin, thi = smax, flo = smin, fhi = smax;
    bool ht = gvn_eval_select_arm_guarded(ctx, sel->operands[1], bits, cmps, t_true, ng,
                                          use_ctx_ranges, &tlo, &thi, depth);
    bool hf = gvn_eval_select_arm_guarded(ctx, sel->operands[2], bits, cmps, t_false, ng,
                                          use_ctx_ranges, &flo, &fhi, depth);
    if (ht && hf) {
        int64_t rlo = (tlo < flo) ? tlo : flo;
        int64_t rhi = (thi > fhi) ? thi : fhi;
        if (rlo <= rhi && (rlo > smin || rhi < smax)) {
            *lo_out = rlo;
            *hi_out = rhi;
            return true;
        }
    }
    return false;
}

static bool gvn_find_edge_guard(GvnCtx *ctx, PirBlockId pred, PirBlockId succ,
                                const PirInst **cmp_out, bool *cmp_true_out);
static void gvn_tighten_from_guard(GvnCtx *ctx, PirValueId v, uint32_t bits,
                                   const PirInst *cmp, bool cmp_true,
                                   int64_t *lo_io, int64_t *hi_io);

/* Tighten `arg` along up to 4 single-predecessor edge guards leading into `merge_b`
 * (e.g. 3-way Clamp CFG diamond: `if v < Lo => Lo; elsif v > Hi => Hi; else => v`). */
static bool gvn_tighten_edge_chain(GvnCtx *ctx, PirBlockId pred, PirBlockId merge_b,
                                   PirOperand arg, uint32_t bits, bool allow_nonconst_lim,
                                   int64_t *lo_io, int64_t *hi_io) {
    if (arg.kind != PIR_OPER_VAL) return false;
    PirValueId av = resolve_alias(ctx, arg.u.val);
    PirBlockId stop_b = (merge_b < ctx->dom->num_blocks) ? ctx->dom->idom[merge_b] : 0u;
    PirBlockId cur_p = pred;
    PirBlockId cur_s = merge_b;
    bool tightened = false;
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        const PirInst *ecmp = NULL;
        bool etrue = false;
        if (gvn_find_edge_guard(ctx, cur_p, cur_s, &ecmp, &etrue) && ecmp) {
            int64_t prev_lo = *lo_io, prev_hi = *hi_io;
            if (allow_nonconst_lim) {
                gvn_tighten_from_guard(ctx, av, bits, ecmp, etrue, lo_io, hi_io);
                if (*lo_io != prev_lo || *hi_io != prev_hi) tightened = true;
            }
            if (gvn_refine_select_arm(ctx, ecmp, etrue, arg, bits, lo_io, hi_io)) {
                tightened = true;
            }
        }
        if (cur_p == 0u || cur_p == merge_b || cur_p == stop_b ||
            cur_p >= ctx->cfg->num_blocks || ctx->cfg->preds[cur_p].len != 1u) {
            break;
        }
        PirBlockId up = ctx->cfg->preds[cur_p].data[0];
        if (up == cur_p || up == merge_b) break;
        cur_s = cur_p;
        cur_p = up;
    }
    return tightened;
}

static bool gvn_static_val_range(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                 int64_t *lo_out, int64_t *hi_out, int depth) {
    if (depth > 2 || bits == 0u || bits > 64u) return false;
    uint64_t kc = 0u;
    if (gvn_get_const_any(ctx, op, bits, &kc)) {
        int64_t sv = pir_sext_bits(kc, bits);
        *lo_out = sv;
        *hi_out = sv;
        return true;
    }
    if (op.kind != PIR_OPER_VAL) return false;
    PirValueId v = resolve_alias(ctx, op.u.val);
    if (v >= ctx->fn->values.len) return false;
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) {
        /* Handle non-loop merge block parameters (e.g. un-if-converted Clamp diamond
         * feeding a loop backedge). */
        PirBlockId db = ctx->fn->values.data[v].def_block;
        if (depth <= 1 && db != PIR_INVALID_ID && db != 0u && db < ctx->fn->blocks.len) {
            const PirBlock *mblk = &ctx->fn->blocks.data[db];
            const PirBlockIdVec *preds = &ctx->cfg->preds[db];
            uint32_t pidx = ctx->fn->values.data[v].param_index;
            if (pidx < mblk->params.len && mblk->params.data[pidx] == v &&
                preds->len >= 2u && preds->len <= 8u) {
                for (uint32_t pi = 0u; pi < preds->len; ++pi) {
                    if (pir_dom_dominates(ctx->dom, db, preds->data[pi])) return false;
                }
                int64_t ulo = smax, uhi = smin;
                for (uint32_t pi = 0u; pi < preds->len; ++pi) {
                    const PirBranchTarget *mbt = pir_edge_get_unique_target(ctx->fn, preds->data[pi], db);
                    if (!mbt || mbt->arg_count != mblk->params.len) return false;
                    PirOperand marg = mbt->args[pidx];
                    int64_t alo = smin, ahi = smax;
                    bool got = gvn_static_val_range(ctx, marg, bits, &alo, &ahi, depth + 1);
                    if (gvn_tighten_edge_chain(ctx, preds->data[pi], db, marg, bits, false, &alo, &ahi)) {
                        got = true;
                    }
                    if (!got || alo > ahi) return false;
                    if (alo < ulo) ulo = alo;
                    if (ahi > uhi) uhi = ahi;
                }
                if (ulo <= uhi && (ulo > smin || uhi < smax)) {
                    *lo_out = ulo;
                    *hi_out = uhi;
                    return true;
                }
            }
        }
        return false;
    }
    const PirInst *d = &ctx->fn->insts.data[did];

    if (d->op == PIR_OP_REM_S && d->operand_count == 2u &&
        pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc)) {
        int64_t sb = pir_sext_bits(kc, bits);
        if (sb != 0 && sb != smin) {
            int64_t mag = (sb < 0) ? -sb : sb;
            *lo_out = -(mag - 1);
            *hi_out = mag - 1;
            return true;
        }
    } else if (d->op == PIR_OP_REM_U && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc)) {
        if (kc > 0u && kc - 1u <= (uint64_t)smax) {
            *lo_out = 0;
            *hi_out = (int64_t)(kc - 1u);
            return true;
        }
    } else if (d->op == PIR_OP_SHR && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc) &&
               kc >= 1u && kc < (uint64_t)bits) {
        int64_t alo = smin, ahi = smax;
        if (gvn_static_val_range(ctx, d->operands[0], bits, &alo, &ahi, depth + 1) && alo >= 0) {
            *lo_out = (int64_t)((uint64_t)alo >> kc);
            *hi_out = (int64_t)((uint64_t)ahi >> kc);
        } else {
            *lo_out = 0;
            *hi_out = (int64_t)(pir_mask_bits(bits) >> kc);
        }
        return true;
    } else if (d->op == PIR_OP_SAR && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc) &&
               kc >= 1u && kc < (uint64_t)bits) {
        int64_t alo = smin, ahi = smax;
        (void)gvn_static_val_range(ctx, d->operands[0], bits, &alo, &ahi, depth + 1);
        *lo_out = gvn_sar_i64(alo, (uint32_t)kc);
        *hi_out = gvn_sar_i64(ahi, (uint32_t)kc);
        return true;
    } else if (d->op == PIR_OP_DIV_U && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc) &&
               kc >= 2u) {
        int64_t alo = smin, ahi = smax;
        if (gvn_static_val_range(ctx, d->operands[0], bits, &alo, &ahi, depth + 1) && alo >= 0) {
            *lo_out = (int64_t)((uint64_t)alo / kc);
            *hi_out = (int64_t)((uint64_t)ahi / kc);
            return true;
        }
        uint64_t mq = pir_mask_bits(bits) / kc;
        if (mq <= (uint64_t)smax) {
            *lo_out = 0;
            *hi_out = (int64_t)mq;
            return true;
        }
    } else if (d->op == PIR_OP_DIV_S && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits && gvn_get_const_any(ctx, d->operands[1], bits, &kc)) {
        int64_t sb = pir_sext_bits(kc, bits);
        if (sb >= 2) {
            int64_t alo = smin, ahi = smax;
            (void)gvn_static_val_range(ctx, d->operands[0], bits, &alo, &ahi, depth + 1);
            *lo_out = alo / sb;
            *hi_out = ahi / sb;
            return true;
        }
    } else if (d->op == PIR_OP_AND && d->operand_count == 2u &&
               pir_scalar_int_bits(d->ty) == bits) {
        bool c1 = gvn_get_const_any(ctx, d->operands[1], bits, &kc);
        bool c0 = !c1 && gvn_get_const_any(ctx, d->operands[0], bits, &kc);
        if ((c1 || c0) && kc <= (uint64_t)smax) {
            int64_t rhi = (int64_t)kc;
            int64_t xlo = smin, xhi = smax;
            if (gvn_static_val_range(ctx, c1 ? d->operands[0] : d->operands[1],
                                     bits, &xlo, &xhi, depth + 1) &&
                xlo >= 0 && xhi < rhi) {
                rhi = xhi;
            }
            *lo_out = 0;
            *hi_out = rhi;
            return true;
        }
    } else if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits > 0u && sbits < bits && sbits <= 62u) {
            *lo_out = 0;
            *hi_out = (int64_t)((UINT64_C(1) << sbits) - 1u);
            return true;
        }
    } else if (d->op == PIR_OP_SELECT && d->operand_count == 3u &&
               pir_scalar_int_bits(d->ty) == bits) {
        return gvn_eval_select_range(ctx, d, bits, false, lo_out, hi_out, depth);
    } else if (d->op == PIR_OP_LOAD && d->operand_count == 1u &&
               ctx->alloca_val_map && ctx->alloca_ranges &&
               d->operands[0].kind == PIR_OPER_VAL) {
        PirValueId pv = resolve_alias(ctx, d->operands[0].u.val);
        if (pv < ctx->init_nvals) {
            int32_t ci = ctx->alloca_val_map[pv];
            if (ci >= 0 && (uint32_t)ci < ctx->alloca_range_cnt &&
                ctx->alloca_ranges[ci].valid &&
                ctx->alloca_ranges[ci].bits == (uint8_t)bits) {
                *lo_out = ctx->alloca_ranges[ci].slo;
                *hi_out = ctx->alloca_ranges[ci].shi;
                return true;
            }
        }
    }
    return false;
}

static bool gvn_ovf_checked_on_block(GvnCtx *ctx, const PirInst *bd, PirValueId bv,
                                     PirBlockId target_blk) {
    PirValueId ov_v = bd->results[1];
    if (ov_v == PIR_INVALID_ID || ov_v >= ctx->nvals) return false;
    if (ctx->ranges && ctx->ranges[ov_v].valid &&
        ctx->ranges[ov_v].slo == 0 && ctx->ranges[ov_v].shi == 0) {
        return true;
    }
    PirBlockId db = ctx->fn->values.data[bv].def_block;
    if (db == PIR_INVALID_ID || db >= ctx->fn->blocks.len) return false;
    const PirBlock *dblk = &ctx->fn->blocks.data[db];
    if (dblk->insts.len == 0u) return false;
    const PirInst *dterm = &ctx->fn->insts.data[dblk->insts.data[dblk->insts.len - 1u]];
    if (dterm->op != PIR_OP_BR || dterm->operand_count < 1u ||
        dterm->operands[0].kind != PIR_OPER_VAL ||
        dterm->targets[0].target == dterm->targets[1].target) {
        return false;
    }
    if (resolve_alias(ctx, dterm->operands[0].u.val) != ov_v) return false;
    PirBlockId ok_blk = dterm->targets[1].target;
    if (ok_blk >= ctx->fn->blocks.len) return false;
    return ctx->cfg->preds[ok_blk].len == 1u &&
           pir_dom_dominates(ctx->dom, ok_blk, target_blk);
}

static bool gvn_find_edge_guard(GvnCtx *ctx, PirBlockId pred, PirBlockId succ,
                                const PirInst **cmp_out, bool *cmp_true_out) {
    if (pred >= ctx->fn->blocks.len) return false;
    const PirBlock *pb = &ctx->fn->blocks.data[pred];
    if (pb->insts.len == 0u) return false;
    const PirInst *pt = &ctx->fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
    PirBlockId branch_blk = pred;
    PirBlockId taken_tgt  = succ;
    if (pt->op == PIR_OP_JMP && pt->targets[0].target == succ &&
        ctx->cfg->preds[pred].len == 1u) {
        branch_blk = ctx->cfg->preds[pred].data[0];
        taken_tgt  = pred;
        if (branch_blk >= ctx->fn->blocks.len) return false;
        const PirBlock *bb = &ctx->fn->blocks.data[branch_blk];
        if (bb->insts.len == 0u) return false;
        pt = &ctx->fn->insts.data[bb->insts.data[bb->insts.len - 1u]];
    }
    if (pt->op != PIR_OP_BR || pt->operand_count < 1u ||
        pt->operands[0].kind != PIR_OPER_VAL ||
        pt->targets[0].target == pt->targets[1].target) {
        return false;
    }
    bool is_t = false;
    if (pt->targets[0].target == taken_tgt)      is_t = true;
    else if (pt->targets[1].target == taken_tgt) is_t = false;
    else return false;
    PirValueId cv = resolve_alias(ctx, pt->operands[0].u.val);
    if (cv >= ctx->fn->values.len) return false;
    PirInstId cid = ctx->fn->values.data[cv].def_inst;
    if (cid == PIR_INVALID_ID) return false;
    *cmp_out      = &ctx->fn->insts.data[cid];
    *cmp_true_out = is_t;
    return true;
}

static void gvn_tighten_from_guard(GvnCtx *ctx, PirValueId v, uint32_t bits,
                                   const PirInst *cmp, bool cmp_true,
                                   int64_t *lo_io, int64_t *hi_io) {
    if (!cmp || cmp->operand_count != 2u || pir_scalar_int_bits(cmp->ty) != bits) return;
    PirOpcode cop = cmp->op;
    if (!cmp_true && !pir_cmp_invert(cop, &cop)) return;
    bool lhs_is_v = (cmp->operands[0].kind == PIR_OPER_VAL &&
                     resolve_alias(ctx, cmp->operands[0].u.val) == v);
    bool rhs_is_v = (cmp->operands[1].kind == PIR_OPER_VAL &&
                     resolve_alias(ctx, cmp->operands[1].u.val) == v);
    if (!lhs_is_v && !rhs_is_v) return;
    if (rhs_is_v && !pir_cmp_swap(cop, &cop)) return;
    PirOperand lim_op = lhs_is_v ? cmp->operands[1] : cmp->operands[0];
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    int64_t llo = smin, lhi = smax;
    bool has_lim = gvn_get_srange(ctx, lim_op, bits, &llo, &lhi);
    int64_t nlo = *lo_io, nhi = *hi_io;
    if (cop == PIR_OP_CMP_LT_S && lhi > smin) {
        if (lhi - 1 < nhi) nhi = lhi - 1;
    } else if (cop == PIR_OP_CMP_LE_S) {
        if (lhi < nhi) nhi = lhi;
    } else if (cop == PIR_OP_CMP_GT_S && llo < smax) {
        if (llo + 1 > nlo) nlo = llo + 1;
    } else if (cop == PIR_OP_CMP_GE_S) {
        if (llo > nlo) nlo = llo;
    } else if (cop == PIR_OP_CMP_EQ) {
        if (llo > nlo) nlo = llo;
        if (lhi < nhi) nhi = lhi;
    } else if (cop == PIR_OP_CMP_NE && has_lim && llo == lhi) {
        if (llo == nlo && nlo < nhi) nlo++;
        else if (llo == nhi && nhi > nlo) nhi--;
    } else if (has_lim && llo >= 0) {
        if (cop == PIR_OP_CMP_LT_U && lhi > 0) {
            if (0 > nlo) nlo = 0;
            if (lhi - 1 < nhi) nhi = lhi - 1;
        } else if (cop == PIR_OP_CMP_LE_U) {
            if (0 > nlo) nlo = 0;
            if (lhi < nhi) nhi = lhi;
        } else if (cop == PIR_OP_CMP_GT_U && *lo_io >= 0 && llo < smax) {
            if (llo + 1 > nlo) nlo = llo + 1;
        } else if (cop == PIR_OP_CMP_GE_U && *lo_io >= 0) {
            if (llo > nlo) nlo = llo;
        }
    }
    if (nlo <= nhi) {
        *lo_io = nlo;
        *hi_io = nhi;
    }
}

/* Collect leaf comparison conjuncts implied by (cond_op == want_true). */
static void gvn_collect_cond_conjuncts(GvnCtx *ctx, PirOperand cond_op, bool want_true,
                                       const PirInst **cmps, bool *trues,
                                       uint32_t *ncmp, uint32_t max_cmps, int depth) {
    if (depth > 4 || *ncmp >= max_cmps || cond_op.kind != PIR_OPER_VAL) return;
    PirValueId cv = resolve_alias(ctx, cond_op.u.val);
    if (cv >= ctx->fn->values.len) return;
    PirInstId cid = ctx->fn->values.data[cv].def_inst;
    if (cid == PIR_INVALID_ID) return;
    const PirInst *d = &ctx->fn->insts.data[cid];
    if (d->op == PIR_OP_AND && want_true && d->operand_count == 2u) {
        gvn_collect_cond_conjuncts(ctx, d->operands[0], true, cmps, trues, ncmp, max_cmps, depth + 1);
        gvn_collect_cond_conjuncts(ctx, d->operands[1], true, cmps, trues, ncmp, max_cmps, depth + 1);
        return;
    }
    if (d->op == PIR_OP_OR && !want_true && d->operand_count == 2u) {
        gvn_collect_cond_conjuncts(ctx, d->operands[0], false, cmps, trues, ncmp, max_cmps, depth + 1);
        gvn_collect_cond_conjuncts(ctx, d->operands[1], false, cmps, trues, ncmp, max_cmps, depth + 1);
        return;
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
        gvn_collect_cond_conjuncts(ctx, d->operands[0], want_true, cmps, trues, ncmp, max_cmps, depth + 1);
        return;
    }
    if (d->op == PIR_OP_XOR && d->operand_count == 2u) {
        uint32_t vbits = pir_scalar_int_bits(d->ty);
        uint64_t xc = 0u;
        if (vbits > 0u && vbits <= 64u) {
            PirOperand other;
            bool ok = false;
            if (get_int_const(ctx, d->operands[1], vbits, &xc) && xc == 1u) { other = d->operands[0]; ok = true; }
            else if (get_int_const(ctx, d->operands[0], vbits, &xc) && xc == 1u) { other = d->operands[1]; ok = true; }
            if (ok && other.kind == PIR_OPER_VAL) {
                uint64_t hi_m = pir_mask_bits(vbits) & ~UINT64_C(1);
                if ((gvn_known_zero_bits_op(ctx, other, vbits, 0) & hi_m) == hi_m) {
                    gvn_collect_cond_conjuncts(ctx, other, !want_true, cmps, trues, ncmp, max_cmps, depth + 1);
                    return;
                }
            }
        }
    }
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U && d->operand_count == 2u) {
        cmps[*ncmp]  = d;
        trues[*ncmp] = want_true;
        (*ncmp)++;
    }
}

/* Evaluate signed range of `op` assuming loop param `iv` lies in [iv_lo, iv_hi].
 * Returns false if any intermediate arithmetic could overflow signed `bits`. */
static bool gvn_eval_inductive_range(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                     PirValueId iv, int64_t iv_lo, int64_t iv_hi,
                                     int64_t *lo_out, int64_t *hi_out, int depth) {
    if (depth > 4 || bits == 0u || bits > 64u) return false;
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    uint64_t kc = 0u;
    if (gvn_get_const_any(ctx, op, bits, &kc)) {
        int64_t sv = pir_sext_bits(kc, bits);
        *lo_out = sv;
        *hi_out = sv;
        return true;
    }
    if (op.kind != PIR_OPER_VAL) return false;
    PirValueId v = resolve_alias(ctx, op.u.val);
    if (v == iv) {
        *lo_out = iv_lo;
        *hi_out = iv_hi;
        return true;
    }
    if (v >= ctx->fn->values.len) return false;
    int64_t dlo = smin, dhi = smax;
    if (gvn_get_srange(ctx, pir_op_val(v, ctx->fn->values.data[v].type), bits, &dlo, &dhi)) {
        *lo_out = dlo;
        *hi_out = dhi;
        return true;
    }
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, lo_out, hi_out, depth + 1);
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits > 0u && sbits < bits && sbits <= 62u) {
            *lo_out = 0;
            *hi_out = (int64_t)((UINT64_C(1) << sbits) - 1u);
            return true;
        }
        return false;
    }
    if (d->operand_count != 2u || pir_scalar_int_bits(d->ty) != bits) return false;
    if (d->op == PIR_OP_ADD || (d->op == PIR_OP_ADD_OVF_S && d->results[0] == v) ||
        d->op == PIR_OP_SUB || (d->op == PIR_OP_SUB_OVF_S && d->results[0] == v)) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (!gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1) ||
            !gvn_eval_inductive_range(ctx, d->operands[1], bits, iv, iv_lo, iv_hi, &blo, &bhi, depth + 1)) {
            return false;
        }
        bool is_add = (d->op == PIR_OP_ADD || d->op == PIR_OP_ADD_OVF_S);
        int64_t rlo = 0, rhi = 0;
        bool ok = is_add
            ? (gvn_safe_add_i64(alo, blo, &rlo) && gvn_safe_add_i64(ahi, bhi, &rhi))
            : (gvn_safe_sub_i64(alo, bhi, &rlo) && gvn_safe_sub_i64(ahi, blo, &rhi));
        if (ok && rlo >= smin && rhi <= smax) {
            *lo_out = rlo;
            *hi_out = rhi;
            return true;
        }
        return false;
    }
    if (d->op == PIR_OP_MUL || (d->op == PIR_OP_MUL_OVF_S && d->results[0] == v)) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (!gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1) ||
            !gvn_eval_inductive_range(ctx, d->operands[1], bits, iv, iv_lo, iv_hi, &blo, &bhi, depth + 1)) {
            return false;
        }
        int64_t xs[2] = { alo, ahi };
        int64_t ys[2] = { blo, bhi };
        int64_t rlo = INT64_MAX, rhi = INT64_MIN;
        for (int xi = 0; xi < 2; ++xi) {
            for (int yi = 0; yi < 2; ++yi) {
                int64_t xa = xs[xi], yb = ys[yi];
                uint64_t ua = (xa < 0) ? (UINT64_C(0) - (uint64_t)xa) : (uint64_t)xa;
                uint64_t ub = (yb < 0) ? (UINT64_C(0) - (uint64_t)yb) : (uint64_t)yb;
                int64_t prod = 0;
                if (ua != 0u && ub != 0u) {
                    if (ua > UINT64_MAX / ub) return false;
                    uint64_t up = ua * ub;
                    bool neg = (xa < 0) != (yb < 0);
                    if (!neg) {
                        if (up > (uint64_t)smax) return false;
                        prod = (int64_t)up;
                    } else {
                        uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
                        if (up > neg_lim) return false;
                        prod = (up == (UINT64_C(1) << 63u)) ? INT64_MIN : -(int64_t)up;
                    }
                }
                if (prod < rlo) rlo = prod;
                if (prod > rhi) rhi = prod;
            }
        }
        if (rlo >= smin && rhi <= smax && rlo <= rhi) {
            *lo_out = rlo;
            *hi_out = rhi;
            return true;
        }
        return false;
    }
    if (d->op == PIR_OP_SHL && gvn_get_const_any(ctx, d->operands[1], bits, &kc) && kc < (uint64_t)bits) {
        int64_t alo = 0, ahi = 0;
        if (!gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1)) {
            return false;
        }
        if (kc == 0u) { *lo_out = alo; *hi_out = ahi; return true; }
        uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
        bool lo_ok = (alo >= 0) ? ((uint64_t)alo <= ((uint64_t)smax >> kc))
                                : ((UINT64_C(0) - (uint64_t)alo) <= (neg_lim >> kc));
        bool hi_ok = (ahi >= 0) ? ((uint64_t)ahi <= ((uint64_t)smax >> kc))
                                : ((UINT64_C(0) - (uint64_t)ahi) <= (neg_lim >> kc));
        if (lo_ok && hi_ok) {
            int64_t rlo = (alo >= 0) ? (int64_t)((uint64_t)alo << kc)
                                     : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)alo) << kc));
            int64_t rhi = (ahi >= 0) ? (int64_t)((uint64_t)ahi << kc)
                                     : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)ahi) << kc));
            if (rlo >= smin && rhi <= smax && rlo <= rhi) {
                *lo_out = rlo;
                *hi_out = rhi;
                return true;
            }
        }
        return false;
    }
    if (d->op == PIR_OP_AND &&
        (gvn_get_const_any(ctx, d->operands[1], bits, &kc) || gvn_get_const_any(ctx, d->operands[0], bits, &kc)) &&
        kc <= (uint64_t)smax) {
        *lo_out = 0;
        *hi_out = (int64_t)kc;
        return true;
    }
    if (d->op == PIR_OP_SHR && gvn_get_const_any(ctx, d->operands[1], bits, &kc) && kc < (uint64_t)bits) {
        int64_t alo = 0, ahi = 0;
        if (kc == 0u) {
            return gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, lo_out, hi_out, depth + 1);
        }
        if (gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1) && alo >= 0) {
            *lo_out = (int64_t)((uint64_t)alo >> kc);
            *hi_out = (int64_t)((uint64_t)ahi >> kc);
        } else {
            *lo_out = 0;
            *hi_out = (int64_t)(pir_mask_bits(bits) >> kc);
        }
        return true;
    }
    if (d->op == PIR_OP_SAR && gvn_get_const_any(ctx, d->operands[1], bits, &kc) && kc < (uint64_t)bits) {
        int64_t alo = smin, ahi = smax;
        (void)gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1);
        *lo_out = gvn_sar_i64(alo, (uint32_t)kc);
        *hi_out = gvn_sar_i64(ahi, (uint32_t)kc);
        return true;
    }
    if (d->op == PIR_OP_DIV_S && gvn_get_const_any(ctx, d->operands[1], bits, &kc)) {
        int64_t sb = pir_sext_bits(kc, bits);
        if (sb > 0) {
            int64_t alo = smin, ahi = smax;
            if (gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1)) {
                *lo_out = alo / sb;
                *hi_out = ahi / sb;
                return true;
            }
        }
        return false;
    }
    if (d->op == PIR_OP_REM_S && gvn_get_const_any(ctx, d->operands[1], bits, &kc)) {
        int64_t sb = pir_sext_bits(kc, bits);
        if (sb != 0 && sb != smin) {
            int64_t mag = (sb < 0) ? -sb : sb;
            int64_t alo = 0, ahi = 0;
            if (gvn_eval_inductive_range(ctx, d->operands[0], bits, iv, iv_lo, iv_hi, &alo, &ahi, depth + 1) && alo >= 0) {
                *lo_out = 0;
                *hi_out = (ahi < mag - 1) ? ahi : (mag - 1);
            } else {
                *lo_out = -(mag - 1);
                *hi_out = mag - 1;
            }
            return true;
        }
        return false;
    }
    return false;
}

/* Prove bounded wraparound select recurrences on a loop header param `p`:
 *   select(cmp_eq(p, N-1), 0, add(p, 1))              -> [0, N-1]
 *   select(cmp_eq(add(p, 1), N), 0, add(p, 1))        -> [0, N-1]
 *   select(cmp_ge_s/u(add(p, S), M), sub(next, M), next) -> [0, M-1]
 *   (and symmetric swapped arms / inequality / decrement forms). */
static bool gvn_try_inductive_select_range(GvnCtx *ctx, const PirInst *sel, PirValueId p,
                                           uint32_t bits, int64_t ilo, int64_t ihi,
                                           int64_t *lo_out, int64_t *hi_out) {
    if (!sel || sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        pir_scalar_int_bits(sel->ty) != bits) {
        return false;
    }
    if (sel->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cv = resolve_alias(ctx, sel->operands[0].u.val);
    if (cv >= ctx->fn->values.len || ctx->fn->values.data[cv].def_inst == PIR_INVALID_ID) return false;
    const PirInst *cmp = &ctx->fn->insts.data[ctx->fn->values.data[cv].def_inst];
    if (cmp->operand_count != 2u || pir_scalar_int_bits(cmp->ty) != bits) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;

    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    for (int step_arm_idx = 1; step_arm_idx <= 2; ++step_arm_idx) {
        PirOperand step_arm = sel->operands[step_arm_idx];
        PirOperand wrap_arm = sel->operands[3 - step_arm_idx];
        bool step_on_true = (step_arm_idx == 1);
        if (step_arm.kind != PIR_OPER_VAL) continue;
        PirValueId sv = resolve_alias(ctx, step_arm.u.val);
        if (sv >= ctx->fn->values.len || ctx->fn->values.data[sv].def_inst == PIR_INVALID_ID) continue;
        const PirInst *sd = &ctx->fn->insts.data[ctx->fn->values.data[sv].def_inst];
        bool is_add = (sd->op == PIR_OP_ADD || (sd->op == PIR_OP_ADD_OVF_S && sd->results[0] == sv));
        bool is_sub = (sd->op == PIR_OP_SUB || (sd->op == PIR_OP_SUB_OVF_S && sd->results[0] == sv));
        if ((!is_add && !is_sub) || sd->operand_count != 2u || pir_scalar_int_bits(sd->ty) != bits) {
            continue;
        }
        PirOperand inc_op;
        if (sd->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, sd->operands[0].u.val) == p) {
            inc_op = sd->operands[1];
        } else if (is_add && sd->operands[1].kind == PIR_OPER_VAL &&
                   resolve_alias(ctx, sd->operands[1].u.val) == p) {
            inc_op = sd->operands[0];
        } else {
            continue;
        }

        /* Normalize `cop` to hold when `step_arm` is selected. */
        PirOpcode cop = cmp->op;
        if (!step_on_true && !pir_cmp_invert(cop, &cop)) continue;

        /* Extract constant K from cmp(target, K) where target is `p` or `sv` (next). */
        uint64_t ku = 0u;
        PirValueId cmp_lhs_v = PIR_INVALID_ID;
        bool swapped = false;
        if (cmp->operands[0].kind == PIR_OPER_VAL && gvn_get_const_any(ctx, cmp->operands[1], bits, &ku)) {
            cmp_lhs_v = resolve_alias(ctx, cmp->operands[0].u.val);
            swapped = false;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && gvn_get_const_any(ctx, cmp->operands[0], bits, &ku)) {
            cmp_lhs_v = resolve_alias(ctx, cmp->operands[1].u.val);
            swapped = true;
        } else {
            continue;
        }
        if (swapped && !pir_cmp_swap(cop, &cop)) continue;
        if (cmp_lhs_v != p && cmp_lhs_v != sv) continue;

        int64_t K = pir_sext_bits(ku, bits);

        /* Pattern A: modular wraparound select(next < M, next, next - M) with next = p + S. */
        if (cmp_lhs_v == sv && is_add && K > 0 && ilo >= 0 && ihi <= K - 1 &&
            (cop == PIR_OP_CMP_LT_S || (cop == PIR_OP_CMP_LT_U && ku <= (uint64_t)smax)) &&
            wrap_arm.kind == PIR_OPER_VAL) {
            PirValueId wv = resolve_alias(ctx, wrap_arm.u.val);
            if (wv < ctx->fn->values.len && ctx->fn->values.data[wv].def_inst != PIR_INVALID_ID) {
                const PirInst *wd = &ctx->fn->insts.data[ctx->fn->values.data[wv].def_inst];
                uint64_t mk = 0u;
                bool is_sub_m = (wd->op == PIR_OP_SUB && wd->operand_count == 2u &&
                                 pir_scalar_int_bits(wd->ty) == bits &&
                                 wd->operands[0].kind == PIR_OPER_VAL &&
                                 resolve_alias(ctx, wd->operands[0].u.val) == sv &&
                                 gvn_get_const_any(ctx, wd->operands[1], bits, &mk) &&
                                 pir_sext_bits(mk, bits) == K);
                int64_t slo = 0, shi = 0;
                if (is_sub_m && gvn_get_srange(ctx, inc_op, bits, &slo, &shi) &&
                    slo >= 0 && shi <= K) {
                    int64_t max_next = 0;
                    if (gvn_safe_add_i64(K - 1, shi, &max_next) && max_next <= smax) {
                        *lo_out = 0;
                        *hi_out = K - 1;
                        return true;
                    }
                }
            }
        }

        /* Pattern B: +/-1 step with constant/bounded wrap_arm. */
        uint64_t inc_u = 0u;
        if (!gvn_get_const_any(ctx, inc_op, bits, &inc_u)) continue;
        int64_t step = pir_sext_bits(inc_u, bits);
        if (is_sub) {
            if (step == INT64_MIN) continue;
            step = -step;
        }
        if (step != 1 && step != -1) continue;

        int64_t wlo = smin, whi = smax;
        if (!gvn_get_srange(ctx, wrap_arm, bits, &wlo, &whi) &&
            !gvn_static_val_range(ctx, wrap_arm, bits, &wlo, &whi, 0)) {
            continue;
        }
        int64_t clo = (ilo < wlo) ? ilo : wlo;
        int64_t chi = (ihi > whi) ? ihi : whi;

        if (step == 1 && cmp_lhs_v == p) {
            if (cop == PIR_OP_CMP_NE && chi <= K && clo <= K) {
                *lo_out = clo; *hi_out = K; return true;
            }
            if ((cop == PIR_OP_CMP_LT_S || (cop == PIR_OP_CMP_LT_U && clo >= 0 && ku <= (uint64_t)smax)) &&
                clo <= K) {
                int64_t hi_c = (chi > K) ? chi : K;
                *lo_out = clo; *hi_out = hi_c; return true;
            }
            if ((cop == PIR_OP_CMP_LE_S || (cop == PIR_OP_CMP_LE_U && clo >= 0 && ku <= (uint64_t)smax)) &&
                K < smax && clo <= K + 1) {
                int64_t hi_c = (chi > K + 1) ? chi : (K + 1);
                *lo_out = clo; *hi_out = hi_c; return true;
            }
        } else if (step == 1 && cmp_lhs_v == sv) {
            if (cop == PIR_OP_CMP_NE && K > smin && chi <= K - 1 && clo <= K - 1) {
                *lo_out = clo; *hi_out = K - 1; return true;
            }
            if ((cop == PIR_OP_CMP_LT_S || (cop == PIR_OP_CMP_LT_U && clo >= 0 && ku <= (uint64_t)smax)) &&
                K > smin && chi <= K - 1 && clo <= K - 1) {
                *lo_out = clo; *hi_out = K - 1; return true;
            }
            if ((cop == PIR_OP_CMP_LE_S || (cop == PIR_OP_CMP_LE_U && clo >= 0 && ku <= (uint64_t)smax)) &&
                K < smax && chi <= K && clo <= K) {
                *lo_out = clo; *hi_out = K; return true;
            }
        } else if (step == -1 && cmp_lhs_v == p) {
            if (cop == PIR_OP_CMP_NE && clo >= K && K <= chi) {
                *lo_out = K; *hi_out = chi; return true;
            }
            if ((cop == PIR_OP_CMP_GT_S || (cop == PIR_OP_CMP_GT_U && clo >= 0 && ku <= (uint64_t)smax)) &&
                K <= chi) {
                int64_t lo_c = (clo < K) ? clo : K;
                *lo_out = lo_c; *hi_out = chi; return true;
            }
            if ((cop == PIR_OP_CMP_GE_S || (cop == PIR_OP_CMP_GE_U && clo >= 0 && ku <= (uint64_t)smax && K > 0)) &&
                K > smin && K - 1 <= chi) {
                int64_t lo_c = (clo < K - 1) ? clo : (K - 1);
                *lo_out = lo_c; *hi_out = chi; return true;
            }
        }
    }
    return false;
}

/* Join incoming edge ranges for non-loop merge block parameters (e.g. diamond
 * `if (pos > 255) win_start = pos - 255; else win_start = 0;`). */
static void gvn_apply_merge_phi_ranges(GvnCtx *ctx, PirBlockId b) {
    const PirBlock *blk = &ctx->fn->blocks.data[b];
    const PirBlockIdVec *preds = &ctx->cfg->preds[b];
    if (blk->params.len == 0u || preds->len < 2u || preds->len > 8u) return;
    for (uint32_t pi = 0u; pi < preds->len; ++pi) {
        if (pir_dom_dominates(ctx->dom, b, preds->data[pi])) return;
    }

    const PirBranchTarget *bts[8];
    for (uint32_t pi = 0u; pi < preds->len; ++pi) {
        bts[pi] = pir_edge_get_unique_target(ctx->fn, preds->data[pi], b);
        if (!bts[pi] || bts[pi]->arg_count != blk->params.len) return;
    }

    for (uint32_t k = 0u; k < blk->params.len; ++k) {
        PirValueId p = blk->params.data[k];
        if (p >= ctx->nvals) continue;
        uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
        if (bits == 0u || bits > 64u) continue;
        int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
        int64_t ulo = smax, uhi = smin;
        bool all_ok = true;
        for (uint32_t pi = 0u; pi < preds->len && all_ok; ++pi) {
            PirOperand arg = bts[pi]->args[k];
            int64_t alo = smin, ahi = smax;
            bool got = gvn_get_srange(ctx, arg, bits, &alo, &ahi) ||
                       gvn_static_val_range(ctx, arg, bits, &alo, &ahi, 0);
            if (arg.kind == PIR_OPER_VAL) {
                if (gvn_tighten_edge_chain(ctx, preds->data[pi], b, arg, bits, true, &alo, &ahi)) {
                    got = true;
                }
            }
            if (!got || alo > ahi) {
                all_ok = false;
                break;
            }
            if (alo < ulo) ulo = alo;
            if (ahi > uhi) uhi = ahi;
        }
        if (all_ok && ulo <= uhi && (ulo > smin || uhi < smax)) {
            gvn_narrow_range(ctx, p, bits, ulo, uhi);
        }
    }
}

static void gvn_apply_loop_iv_ranges(GvnCtx *ctx, PirBlockId b) {
    const PirBlock *blk = &ctx->fn->blocks.data[b];
    if (blk->params.len == 0u || blk->insts.len == 0u || ctx->cfg->preds[b].len != 2u) return;
    PirBlockId p0 = ctx->cfg->preds[b].data[0];
    PirBlockId p1 = ctx->cfg->preds[b].data[1];
    bool d0 = pir_dom_dominates(ctx->dom, b, p0);
    bool d1 = pir_dom_dominates(ctx->dom, b, p1);
    if (d0 == d1) return;
    PirBlockId p_init = d0 ? p1 : p0;
    PirBlockId p_back = d0 ? p0 : p1;
    const PirBranchTarget *it = pir_edge_get_unique_target(ctx->fn, p_init, b);
    const PirBranchTarget *bt = pir_edge_get_unique_target(ctx->fn, p_back, b);
    if (!it || !bt || it->arg_count != blk->params.len || bt->arg_count != blk->params.len) return;

    const PirInst *hdr_cmps[4];
    bool hdr_trues[4];
    uint32_t nhdr = 0u;
    bool rotated_self = (p_back == b);
    if (!rotated_self) {
        PirBlockId cur = b;
        for (uint32_t step_b = 0u; step_b < 4u && nhdr < 4u; ++step_b) {
            const PirBlock *cblk = &ctx->fn->blocks.data[cur];
            if (cblk->insts.len == 0u) break;
            const PirInst *cterm = &ctx->fn->insts.data[cblk->insts.data[cblk->insts.len - 1u]];
            if (cterm->op != PIR_OP_BR || cterm->operand_count < 1u ||
                cterm->targets[0].target == cterm->targets[1].target) {
                break;
            }
            bool t0_in = gvn_is_unique_loop_body_target(ctx, cur, cterm->targets[0].target, p_back);
            bool t1_in = gvn_is_unique_loop_body_target(ctx, cur, cterm->targets[1].target, p_back);
            PirBlockId next_b = PIR_INVALID_ID;
            if (t0_in && !t1_in) {
                gvn_collect_cond_conjuncts(ctx, cterm->operands[0], true, hdr_cmps, hdr_trues, &nhdr, 4u, 0);
                next_b = cterm->targets[0].target;
            } else if (t1_in && !t0_in) {
                gvn_collect_cond_conjuncts(ctx, cterm->operands[0], false, hdr_cmps, hdr_trues, &nhdr, 4u, 0);
                next_b = cterm->targets[1].target;
            } else {
                break;
            }
            if (next_b == cur || next_b == b || next_b == p_back) break;
            cur = next_b;
        }
    }
    const PirInst *latch_cmp = NULL;
    bool latch_cmp_true = false;
    gvn_find_edge_guard(ctx, p_back, b, &latch_cmp, &latch_cmp_true);

    const PirInst *init_cmp = NULL;
    bool init_cmp_true = false;
    gvn_find_edge_guard(ctx, p_init, b, &init_cmp, &init_cmp_true);

    for (uint32_t k = 0u; k < blk->params.len; ++k) {
        PirValueId p = blk->params.data[k];
        if (p >= ctx->nvals) continue;
        uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
        if (bits == 0u || bits > 64u) continue;
        if (bt->args[k].kind != PIR_OPER_VAL) continue;
        PirValueId bv = resolve_alias(ctx, bt->args[k].u.val);
        if (bv >= ctx->nvals) continue;
        PirInstId bdid = ctx->fn->values.data[bv].def_inst;
        if (bdid == PIR_INVALID_ID) continue;
        const PirInst *bd = &ctx->fn->insts.data[bdid];
        int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);

        int64_t ilo = smin, ihi = smax;
        bool has_init = gvn_get_srange(ctx, it->args[k], bits, &ilo, &ihi);
        if (it->args[k].kind == PIR_OPER_VAL && init_cmp) {
            PirValueId iv = resolve_alias(ctx, it->args[k].u.val);
            int64_t prev_lo = ilo, prev_hi = ihi;
            gvn_tighten_from_guard(ctx, iv, bits, init_cmp, init_cmp_true, &ilo, &ihi);
            if (ilo != prev_lo || ihi != prev_hi) has_init = true;
        }

        bool is_iv_add = (bd->op == PIR_OP_ADD || (bd->op == PIR_OP_ADD_OVF_S && bd->results[0] == bv));
        bool is_iv_sub = (bd->op == PIR_OP_SUB || (bd->op == PIR_OP_SUB_OVF_S && bd->results[0] == bv));
        if ((!is_iv_add && !is_iv_sub) || bd->operand_count != 2u) {
            if (!has_init) continue;
            /* 1) Inductive rem_s(expr(p), M) non-negativity:
             *    if init >= 0, M > 0, and expr(p) over [0, max(ihi, M-1)] is provably
             *    non-negative and non-overflowing, then p in [0, max(ihi, M-1)]. */
            if (bd->op == PIR_OP_REM_S && bd->operand_count == 2u &&
                pir_scalar_int_bits(bd->ty) == bits && ilo >= 0) {
                uint64_t mu = 0u;
                if (gvn_get_const_any(ctx, bd->operands[1], bits, &mu)) {
                    int64_t M = pir_sext_bits(mu, bits);
                    if (M > 0) {
                        int64_t hi_cand = (ihi > M - 1) ? ihi : (M - 1);
                        int64_t elo = 0, ehi = 0;
                        if (gvn_eval_inductive_range(ctx, bd->operands[0], bits, p, 0, hi_cand, &elo, &ehi, 0) &&
                            elo >= 0) {
                            gvn_narrow_range(ctx, p, bits, 0, hi_cand);
                            continue;
                        }
                    }
                }
            }
            /* 2) Halving PHI recurrences: div_s/div_u by C >= 2, shr/sar by 1 <= S < bits. */
            if ((bd->op == PIR_OP_DIV_S || bd->op == PIR_OP_DIV_U ||
                 bd->op == PIR_OP_SHR || bd->op == PIR_OP_SAR) &&
                bd->operand_count == 2u && pir_scalar_int_bits(bd->ty) == bits &&
                bd->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, bd->operands[0].u.val) == p) {
                uint64_t cu = 0u;
                if (gvn_get_const_any(ctx, bd->operands[1], bits, &cu)) {
                    int64_t blo = smin, bhi = smax;
                    bool got_half = false;
                    if (bd->op == PIR_OP_SHR && cu >= 1u && cu < (uint64_t)bits) {
                        if (ilo >= 0) {
                            blo = 0;
                            bhi = (int64_t)((uint64_t)ihi >> cu);
                        } else {
                            blo = 0;
                            bhi = (int64_t)(pir_mask_bits(bits) >> cu);
                        }
                        got_half = true;
                    } else if (bd->op == PIR_OP_SAR && cu >= 1u && cu < (uint64_t)bits) {
                        blo = (ilo < 0) ? ilo : 0;
                        bhi = (ihi >= 0) ? ihi : -1;
                        got_half = true;
                    } else if (bd->op == PIR_OP_DIV_U && cu >= 2u) {
                        if (ilo >= 0) {
                            blo = 0;
                            bhi = (int64_t)((uint64_t)ihi / cu);
                            got_half = true;
                        } else {
                            uint64_t mq = pir_mask_bits(bits) / cu;
                            if (mq <= (uint64_t)smax) {
                                blo = 0;
                                bhi = (int64_t)mq;
                                got_half = true;
                            }
                        }
                    } else if (bd->op == PIR_OP_DIV_S) {
                        int64_t sb = pir_sext_bits(cu, bits);
                        if (sb >= 2) {
                            blo = (ilo < 0) ? ilo : 0;
                            bhi = (ihi > 0) ? ihi : 0;
                            got_half = true;
                        }
                    }
                    if (got_half) {
                        if (latch_cmp) {
                            gvn_tighten_from_guard(ctx, bv, bits, latch_cmp, latch_cmp_true, &blo, &bhi);
                        }
                        int64_t ulo = (ilo < blo) ? ilo : blo;
                        int64_t uhi = (ihi > bhi) ? ihi : bhi;
                        if (ulo <= uhi && (ulo > smin || uhi < smax)) {
                            gvn_narrow_range(ctx, p, bits, ulo, uhi);
                            continue;
                        }
                    }
                }
            }
            /* 3) Doubling / multiplicative-growth PHI recurrences: shl(p, S) or mul(p, C)
             *    with positive init and header upper bound (e.g. FFT `LEN = 2; while (LEN <= 32) LEN *= 2`). */
            if ((bd->op == PIR_OP_SHL || bd->op == PIR_OP_MUL) &&
                bd->operand_count == 2u && pir_scalar_int_bits(bd->ty) == bits &&
                ilo >= 0 && nhdr > 0u) {
                uint64_t factor = 0u;
                bool is_mul_p = false;
                if (bd->op == PIR_OP_SHL && bd->operands[0].kind == PIR_OPER_VAL &&
                    resolve_alias(ctx, bd->operands[0].u.val) == p &&
                    gvn_get_const_any(ctx, bd->operands[1], bits, &factor) &&
                    factor >= 1u && factor < (uint64_t)(bits - 1u)) {
                    factor = UINT64_C(1) << factor;
                    is_mul_p = true;
                } else if (bd->op == PIR_OP_MUL) {
                    if (bd->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, bd->operands[0].u.val) == p &&
                        gvn_get_const_any(ctx, bd->operands[1], bits, &factor)) {
                        is_mul_p = true;
                    } else if (bd->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, bd->operands[1].u.val) == p &&
                               gvn_get_const_any(ctx, bd->operands[0], bits, &factor)) {
                        is_mul_p = true;
                    }
                }
                if (is_mul_p && factor >= 2u && factor <= (uint64_t)smax) {
                    for (uint32_t hi_i = 0u; hi_i < nhdr; ++hi_i) {
                        const PirInst *hc = hdr_cmps[hi_i];
                        if (!hc || hc->operand_count != 2u || pir_scalar_int_bits(hc->ty) != bits) continue;
                        PirOpcode hcop = hc->op;
                        if (!hdr_trues[hi_i] && !pir_cmp_invert(hcop, &hcop)) continue;
                        bool lhs_p = (hc->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, hc->operands[0].u.val) == p);
                        bool rhs_p = (hc->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, hc->operands[1].u.val) == p);
                        if (!lhs_p && !rhs_p) continue;
                        if (rhs_p && !pir_cmp_swap(hcop, &hcop)) continue;
                        PirOperand lim_op = lhs_p ? hc->operands[1] : hc->operands[0];
                        int64_t llo = smin, lhi = smax;
                        if (!gvn_get_srange(ctx, lim_op, bits, &llo, &lhi)) continue;
                        int64_t pre_hi = -1;
                        if ((hcop == PIR_OP_CMP_LE_S || (hcop == PIR_OP_CMP_LE_U && llo >= 0)) && lhi >= 0) {
                            pre_hi = lhi;
                        } else if ((hcop == PIR_OP_CMP_LT_S || (hcop == PIR_OP_CMP_LT_U && llo >= 0)) && lhi > 0) {
                            pre_hi = lhi - 1;
                        }
                        if (pre_hi >= 0 && (uint64_t)pre_hi <= (uint64_t)smax / factor) {
                            int64_t back_hi = (int64_t)((uint64_t)pre_hi * factor);
                            int64_t uhi = (ihi > back_hi) ? ihi : back_hi;
                            gvn_narrow_range(ctx, p, bits, ilo, uhi);
                            break;
                        }
                    }
                    continue;
                }
            }
            /* 4) Bounded wraparound select recurrences (e.g. select(cmp_eq(p, N-1), 0, add(p, 1))). */
            if (bd->op == PIR_OP_SELECT) {
                int64_t slo = smin, shi = smax;
                if (gvn_try_inductive_select_range(ctx, bd, p, bits, ilo, ihi, &slo, &shi) &&
                    slo <= shi && (slo > smin || shi < smax)) {
                    gvn_narrow_range(ctx, p, bits, slo, shi);
                    continue;
                }
            }
            /* 5) Generic non-IV self-bounded loop-carried recurrence (e.g. PRNG Seed := (...) mod M,
             *    or truncated narrow-integer IV backedges like zext(trunc(add b, 1))). */
            int64_t blo = smin, bhi = smax;
            bool has_b = gvn_static_val_range(ctx, bt->args[k], bits, &blo, &bhi, 0);
            if (latch_cmp) {
                int64_t prev_lo = blo, prev_hi = bhi;
                gvn_tighten_from_guard(ctx, bv, bits, latch_cmp, latch_cmp_true, &blo, &bhi);
                if (blo != prev_lo || bhi != prev_hi) has_b = true;
            }
            if (has_b) {
                int64_t ulo = (ilo < blo) ? ilo : blo;
                int64_t uhi = (ihi > bhi) ? ihi : bhi;
                if (ulo > smin || uhi < smax) {
                    gvn_narrow_range(ctx, p, bits, ulo, uhi);
                }
            }
            continue;
        }

        PirOperand step_op;
        bool has_step_op = false;
        if (bd->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, bd->operands[0].u.val) == p) {
            step_op = bd->operands[1];
            has_step_op = true;
        } else if (is_iv_add &&
                   bd->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, bd->operands[1].u.val) == p) {
            step_op = bd->operands[0];
            has_step_op = true;
        }
        if (!has_step_op) continue;

        int64_t step_lo = 0, step_hi = 0;
        uint64_t step_u = 0u;
        if (gvn_get_const_any(ctx, step_op, bits, &step_u)) {
            int64_t s = pir_sext_bits(step_u, bits);
            if (is_iv_sub) {
                if (s == INT64_MIN) continue;
                s = -s;
            }
            step_lo = step_hi = s;
        } else if (step_op.kind == PIR_OPER_VAL) {
            PirValueId sv = resolve_alias(ctx, step_op.u.val);
            if (sv >= ctx->nvals) continue;
            PirBlockId sdb = ctx->fn->values.data[sv].def_block;
            bool loop_inv = (sdb == PIR_INVALID_ID) ||
                            (sdb != b && pir_dom_dominates(ctx->dom, sdb, b));
            if (!loop_inv) continue;
            int64_t slo = smin, shi = smax;
            if (!gvn_get_srange(ctx, pir_op_val(sv, step_op.type), bits, &slo, &shi)) continue;
            if (is_iv_sub) {
                if (slo == INT64_MIN || shi == INT64_MIN) continue;
                step_lo = -shi;
                step_hi = -slo;
            } else {
                step_lo = slo;
                step_hi = shi;
            }
        } else {
            continue;
        }

        bool step_inc = (step_lo >= 0 && step_hi > 0);
        bool step_dec = (step_hi <= 0 && step_lo < 0);
        if (!step_inc && !step_dec) continue;

        bool is_ovf_op = (bd->op == PIR_OP_ADD_OVF_S || bd->op == PIR_OP_SUB_OVF_S);
        bool no_wrap = is_ovf_op
            ? gvn_ovf_checked_on_block(ctx, bd, bv, p_back)
            : ((bd->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_UNSAFE_S)) != 0u);

        int64_t rlo = smin, rhi = smax;
        bool has_tight = false;
        if (latch_cmp && latch_cmp->operand_count == 2u &&
            pir_scalar_int_bits(latch_cmp->ty) == bits) {
            PirOpcode cop = latch_cmp->op;
            if (!latch_cmp_true && !pir_cmp_invert(cop, &cop)) {
                cop = PIR_OP_CONST;
            }
            bool lhs_is_bv = (latch_cmp->operands[0].kind == PIR_OPER_VAL &&
                              resolve_alias(ctx, latch_cmp->operands[0].u.val) == bv);
            bool rhs_is_bv = (latch_cmp->operands[1].kind == PIR_OPER_VAL &&
                              resolve_alias(ctx, latch_cmp->operands[1].u.val) == bv);
            if (rhs_is_bv && !pir_cmp_swap(cop, &cop)) {
                cop = PIR_OP_CONST;
            }
            if (lhs_is_bv || rhs_is_bv) {
                PirOperand lim_op = lhs_is_bv ? latch_cmp->operands[1] : latch_cmp->operands[0];
                int64_t llo = smin, lhi = smax;
                gvn_get_srange(ctx, lim_op, bits, &llo, &lhi);
                if (step_inc) {
                    if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S ||
                        ((cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U) && ilo >= 0 && llo >= 0)) {
                        bool is_lt = (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LT_U);
                        if (!is_lt || (lhi > smin && (cop == PIR_OP_CMP_LT_S || lhi > 0))) {
                            int64_t back_hi = is_lt ? (lhi - 1) : lhi;
                            int64_t hi_b = (ihi > back_hi) ? ihi : back_hi;
                            int64_t max_pre = 0;
                            if (no_wrap ||
                                (gvn_safe_sub_i64(smax, step_hi, &max_pre) && hi_b <= max_pre)) {
                                rlo = ilo; rhi = hi_b; has_tight = true;
                            }
                        }
                    } else if (cop == PIR_OP_CMP_NE && step_lo == 1 && step_hi == 1 &&
                               llo == lhi && ihi < llo && llo <= smax) {
                        rlo = ilo; rhi = llo - 1; has_tight = true;
                    }
                } else {
                    if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) {
                        bool is_gt = (cop == PIR_OP_CMP_GT_S);
                        if (!is_gt || llo < smax) {
                            int64_t back_lo = is_gt ? (llo + 1) : llo;
                            int64_t lo_b = (ilo < back_lo) ? ilo : back_lo;
                            int64_t min_pre = 0;
                            if (no_wrap ||
                                (gvn_safe_sub_i64(smin, step_lo, &min_pre) && lo_b >= min_pre)) {
                                rlo = lo_b; rhi = ihi; has_tight = true;
                            }
                        }
                    }
                }
            }
        }
        if (!has_tight && !rotated_self && nhdr > 0u) {
            for (uint32_t hi_i = 0u; hi_i < nhdr && !has_tight; ++hi_i) {
                const PirInst *hdr_cmp = hdr_cmps[hi_i];
                if (!hdr_cmp || hdr_cmp->operand_count != 2u ||
                    pir_scalar_int_bits(hdr_cmp->ty) != bits) {
                    continue;
                }
                PirOpcode cop = hdr_cmp->op;
                if (!hdr_trues[hi_i] && !pir_cmp_invert(cop, &cop)) continue;
                bool lhs_is_p = (hdr_cmp->operands[0].kind == PIR_OPER_VAL &&
                                 resolve_alias(ctx, hdr_cmp->operands[0].u.val) == p);
                bool rhs_is_p = (hdr_cmp->operands[1].kind == PIR_OPER_VAL &&
                                 resolve_alias(ctx, hdr_cmp->operands[1].u.val) == p);
                if (!lhs_is_p && !rhs_is_p) continue;
                if (rhs_is_p && !pir_cmp_swap(cop, &cop)) continue;
                PirOperand lim_op = lhs_is_p ? hdr_cmp->operands[1] : hdr_cmp->operands[0];
                int64_t llo = smin, lhi = smax;
                bool has_lim = gvn_get_srange(ctx, lim_op, bits, &llo, &lhi);
                if (step_inc) {
                    int64_t max_pre = 0;
                    bool has_mp = gvn_safe_sub_i64(smax, step_hi, &max_pre);
                    if (cop == PIR_OP_CMP_LT_S || (ilo >= 0 && has_lim && llo >= 0 && cop == PIR_OP_CMP_LT_U)) {
                        if (cop == PIR_OP_CMP_LT_U && lhi == 0) {
                            rlo = ilo; rhi = ihi; has_tight = true;
                        } else if (has_mp && lhi > smin && (cop == PIR_OP_CMP_LT_S || lhi > 0) &&
                                   lhi - 1 <= max_pre) {
                            no_wrap = true;
                            int64_t back_hi = (lhi - 1) + step_hi;
                            rlo = ilo;
                            rhi = (ihi > back_hi) ? ihi : back_hi;
                            has_tight = true;
                        } else if (step_lo == 1 && step_hi == 1 &&
                                   (cop == PIR_OP_CMP_LT_S || (ilo >= 0 && has_lim && llo >= 0))) {
                            no_wrap = true;
                        }
                    } else if (cop == PIR_OP_CMP_LE_S ||
                               (ilo >= 0 && has_lim && llo >= 0 && cop == PIR_OP_CMP_LE_U)) {
                        if (has_mp && lhi <= max_pre) {
                            no_wrap = true;
                            int64_t back_hi = lhi + step_hi;
                            rlo = ilo;
                            rhi = (ihi > back_hi) ? ihi : back_hi;
                            has_tight = true;
                        }
                    }
                } else {
                    int64_t min_pre = 0;
                    bool has_mp = gvn_safe_sub_i64(smin, step_lo, &min_pre);
                    if (cop == PIR_OP_CMP_GT_S) {
                        if (has_mp && llo < smax && llo + 1 >= min_pre) {
                            no_wrap = true;
                            int64_t back_lo = (llo + 1) + step_lo;
                            rlo = (ilo < back_lo) ? ilo : back_lo;
                            rhi = ihi;
                            has_tight = true;
                        } else if (step_lo == -1 && step_hi == -1) {
                            no_wrap = true;
                        }
                    } else if (cop == PIR_OP_CMP_GE_S) {
                        if (has_mp && llo >= min_pre) {
                            no_wrap = true;
                            int64_t back_lo = llo + step_lo;
                            rlo = (ilo < back_lo) ? ilo : back_lo;
                            rhi = ihi;
                            has_tight = true;
                        }
                    } else if (ilo >= 0 && has_lim && llo >= 0 && cop == PIR_OP_CMP_GT_U &&
                               llo < smax && llo + 1 + step_lo >= 0) {
                        no_wrap = true;
                        int64_t back_lo = (llo + 1) + step_lo;
                        rlo = (ilo < back_lo) ? ilo : back_lo;
                        rhi = ihi;
                        has_tight = true;
                    }
                }
            }
        }
        if (has_init) {
            if (has_tight) {
                gvn_narrow_range(ctx, p, bits, rlo, rhi);
            } else if (no_wrap) {
                if (step_inc && ilo > smin) gvn_narrow_range(ctx, p, bits, ilo, smax);
                else if (step_dec && ihi < smax) gvn_narrow_range(ctx, p, bits, smin, ihi);
            }
        }
        /* Symbolic IV monotonicity bound: non-wrapping increasing IV satisfies init <=_s p;
         * non-wrapping decreasing IV satisfies p <=_s init (eliminates symbolic array BCE!). */
        if (no_wrap && it->args[k].kind == PIR_OPER_VAL) {
            PirValueId init_v = resolve_alias(ctx, it->args[k].u.val);
            if (step_inc) {
                gvn_push_sym_rel(ctx, init_v, p, bits, GVN_REL_LE_S);
            } else if (step_dec) {
                gvn_push_sym_rel(ctx, p, init_v, bits, GVN_REL_LE_S);
            }
        }
    }
}

static void gvn_propagate_divrem_range(GvnCtx *ctx, const PirInst *ins) {
    if (ins->op != PIR_OP_DIV_S && ins->op != PIR_OP_REM_S &&
        ins->op != PIR_OP_DIV_U && ins->op != PIR_OP_REM_U) {
        return;
    }
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || res >= ctx->nvals || ins->operand_count != 2u) return;
    uint32_t dbits = pir_scalar_int_bits(ins->ty);
    if (dbits == 0u || dbits > 64u) return;
    uint64_t cb = 0u;
    if (!get_int_const(ctx, ins->operands[1], dbits, &cb) || cb == 0u) return;

    int64_t smin = gvn_smin(dbits), smax = gvn_smax(dbits);
    int64_t alo = smin, ahi = smax;
    gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi);

    if (ins->op == PIR_OP_DIV_S) {
        int64_t sb = pir_sext_bits(cb, dbits);
        if (sb > 0) {
            gvn_narrow_range(ctx, res, dbits, alo / sb, ahi / sb);
        } else if (sb < -1) {
            gvn_narrow_range(ctx, res, dbits, ahi / sb, alo / sb);
        } else if (sb == -1 && alo > smin) {
            gvn_narrow_range(ctx, res, dbits, -ahi, -alo);
        }
    } else if (ins->op == PIR_OP_REM_S) {
        int64_t sb = pir_sext_bits(cb, dbits);
        if (sb != 0 && sb != smin) {
            int64_t mag = (sb < 0) ? -sb : sb;
            int64_t rlo = -(mag - 1), rhi = mag - 1;
            if (alo >= 0) {
                rlo = 0;
                if (ahi < rhi) rhi = ahi;
            } else if (ahi <= 0) {
                rhi = 0;
                if (alo > rlo) rlo = alo;
            }
            gvn_narrow_range(ctx, res, dbits, rlo, rhi);
        }
    } else if (ins->op == PIR_OP_DIV_U) {
        if (alo >= 0) {
            gvn_narrow_range(ctx, res, dbits,
                             (int64_t)((uint64_t)alo / cb),
                             (int64_t)((uint64_t)ahi / cb));
        } else {
            uint64_t max_q = pir_mask_bits(dbits) / cb;
            if (max_q <= (uint64_t)smax) {
                gvn_narrow_range(ctx, res, dbits, 0, (int64_t)max_q);
            }
        }
    } else { /* PIR_OP_REM_U */
        if (alo >= 0 && (uint64_t)ahi < cb) {
            gvn_narrow_range(ctx, res, dbits, alo, ahi);
        } else if (cb - 1u <= (uint64_t)smax) {
            gvn_narrow_range(ctx, res, dbits, 0, (int64_t)(cb - 1u));
        }
    }
}

static void gvn_propagate_inst_range(GvnCtx *ctx, PirInst *ins) {
    if (ins->op == PIR_OP_BR && ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL) {
        uint32_t cb = pir_scalar_int_bits(ins->operands[0].type);
        int64_t lo = 0, hi = 0;
        if (cb > 0u && cb <= 64u && gvn_get_srange(ctx, ins->operands[0], cb, &lo, &hi)) {
            if (lo == 0 && hi == 0) {
                ins->operands[0] = pir_op_imm_i(0u, false, ins->operands[0].type);
            } else if (lo > 0 || hi < 0) {
                ins->operands[0] = pir_op_imm_i(1u, false, ins->operands[0].type);
            }
        }
        return;
    }
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || res >= ctx->nvals) return;
    uint32_t dbits = pir_scalar_int_bits(ins->ty);
    if (dbits == 0u || dbits > 64u) return;
    int64_t smin = gvn_smin(dbits), smax = gvn_smax(dbits);

    if (ins->op == PIR_OP_LOAD && ins->operand_count == 1u &&
        ctx->alloca_val_map && ctx->alloca_ranges &&
        ins->operands[0].kind == PIR_OPER_VAL) {
        PirValueId pv = resolve_alias(ctx, ins->operands[0].u.val);
        if (pv < ctx->init_nvals) {
            int32_t ci = ctx->alloca_val_map[pv];
            if (ci >= 0 && (uint32_t)ci < ctx->alloca_range_cnt &&
                ctx->alloca_ranges[ci].valid &&
                ctx->alloca_ranges[ci].bits == (uint8_t)dbits) {
                gvn_narrow_range(ctx, res, dbits,
                                 ctx->alloca_ranges[ci].slo,
                                 ctx->alloca_ranges[ci].shi);
            }
        }
        return;
    }

    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits <= 64u) {
            int64_t lo = 0, hi = 0;
            gvn_get_srange(ctx, ins->operands[0], sbits, &lo, &hi);
            gvn_narrow_range(ctx, res, dbits, lo, hi);
        }
    } else if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits < 64u) {
            int64_t lo = 0, hi = 0;
            if (gvn_get_srange(ctx, ins->operands[0], sbits, &lo, &hi) && lo >= 0) {
                gvn_narrow_range(ctx, res, dbits, lo, hi);
            } else if (sbits < dbits && sbits <= 62u) {
                gvn_narrow_range(ctx, res, dbits, 0, (int64_t)((UINT64_C(1) << sbits) - 1u));
            }
        }
    } else if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        int64_t lo = 0, hi = 0;
        if (sbits > dbits && sbits <= 64u &&
            gvn_get_srange(ctx, ins->operands[0], sbits, &lo, &hi) &&
            lo >= smin && hi <= smax) {
            gvn_narrow_range(ctx, res, dbits, lo, hi);
        }
    } else if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_SUB_OVF_S) &&
               ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        bool ha = gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi);
        bool hb = gvn_get_srange(ctx, ins->operands[1], dbits, &blo, &bhi);
        if (ha || hb) {
            int64_t rlo = 0, rhi = 0;
            bool is_add = (ins->op == PIR_OP_ADD || ins->op == PIR_OP_ADD_OVF_S);
            bool ok = is_add
                ? (gvn_safe_add_i64(alo, blo, &rlo) && gvn_safe_add_i64(ahi, bhi, &rhi))
                : (gvn_safe_sub_i64(alo, bhi, &rlo) && gvn_safe_sub_i64(ahi, blo, &rhi));
            if (ok && rlo >= smin && rhi <= smax) {
                if ((ins->flags & PIR_FLAG_TRAP_S) != 0u) {
                    ins->flags &= ~(uint32_t)PIR_FLAG_TRAP_S;
                }
                gvn_narrow_range(ctx, res, dbits, rlo, rhi);
                if ((ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_SUB_OVF_S) &&
                    ins->results[1] != PIR_INVALID_ID && ins->results[1] < ctx->nvals) {
                    gvn_narrow_range(ctx, ins->results[1], 8u, 0, 0);
                }
            }
        }
        /* Narrow sub(n, q) lower bound from scoped relational-difference facts when non-overflowing. */
        if ((ins->op == PIR_OP_SUB || ins->op == PIR_OP_SUB_OVF_S) &&
            ctx->sym_diffs.len > 0u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL) {
            bool hs = false, hu = false;
            uint64_t gap = gvn_query_sym_diff(ctx, ins->operands[0].u.val,
                                              ins->operands[1].u.val, dbits, &hs, &hu);
            if (gap > 0u && gap <= (uint64_t)smax &&
                gvn_sym_diff_sub_no_signed_ovf(ctx, ins, ins->operands[0], ins->operands[1],
                                               dbits, hs, hu)) {
                gvn_narrow_range(ctx, res, dbits, (int64_t)gap, smax);
            }
        }
        /* Symbolic overflow proof for +/- 1 when x <_s y (so x <= SMAX-1) or y <_s x (x >= SMIN+1). */
        if ((ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_SUB_OVF_S) &&
            ins->results[1] != PIR_INVALID_ID && ins->results[1] < ctx->nvals &&
            ctx->sym_rels.len > 0u) {
            uint64_t kc = 0u;
            PirValueId xv = PIR_INVALID_ID;
            bool need_lt = false;
            if (ins->op == PIR_OP_ADD_OVF_S) {
                if (ins->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[1], dbits, &kc) && kc == 1u) {
                    xv = resolve_alias(ctx, ins->operands[0].u.val);
                    need_lt = true;
                } else if (ins->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[0], dbits, &kc) && kc == 1u) {
                    xv = resolve_alias(ctx, ins->operands[1].u.val);
                    need_lt = true;
                }
            } else if (ins->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[1], dbits, &kc) && kc == 1u) {
                xv = resolve_alias(ctx, ins->operands[0].u.val);
                need_lt = false;
            }
            if (xv != PIR_INVALID_ID) {
                for (uint32_t ri = 0u; ri < ctx->sym_rels.len; ++ri) {
                    const GvnSymRel *sr = &ctx->sym_rels.data[ri];
                    if (sr->bits == (uint8_t)dbits && sr->kind == GVN_REL_LT_S &&
                        ((need_lt && sr->lhs == xv) || (!need_lt && sr->rhs == xv))) {
                        gvn_narrow_range(ctx, ins->results[1], 8u, 0, 0);
                        break;
                    }
                }
            }
        }
    } else if ((ins->op == PIR_OP_MUL || ins->op == PIR_OP_MUL_OVF_S) && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi) &&
            gvn_get_srange(ctx, ins->operands[1], dbits, &blo, &bhi)) {
            int64_t xs[2] = { alo, ahi };
            int64_t ys[2] = { blo, bhi };
            int64_t rlo = INT64_MAX, rhi = INT64_MIN;
            bool ok = true;
            for (int i = 0; i < 2 && ok; ++i) {
                for (int j = 0; j < 2 && ok; ++j) {
                    int64_t a = xs[i], b = ys[j];
                    uint64_t ua = (a < 0) ? (UINT64_C(0) - (uint64_t)a) : (uint64_t)a;
                    uint64_t ub = (b < 0) ? (UINT64_C(0) - (uint64_t)b) : (uint64_t)b;
                    int64_t p = 0;
                    if (ua != 0u && ub != 0u) {
                        if (ua > UINT64_MAX / ub) { ok = false; break; }
                        uint64_t up = ua * ub;
                        bool neg = (a < 0) != (b < 0);
                        if (!neg) {
                            if (up > (uint64_t)smax) { ok = false; break; }
                            p = (int64_t)up;
                        } else {
                            uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
                            if (up > neg_lim) { ok = false; break; }
                            p = (up == (UINT64_C(1) << 63u)) ? INT64_MIN : -(int64_t)up;
                        }
                    }
                    if (p < rlo) rlo = p;
                    if (p > rhi) rhi = p;
                }
            }
            if (ok && rlo >= smin && rhi <= smax) {
                if ((ins->flags & PIR_FLAG_TRAP_S) != 0u) {
                    ins->flags &= ~(uint32_t)PIR_FLAG_TRAP_S;
                }
                gvn_narrow_range(ctx, res, dbits, rlo, rhi);
                if (ins->op == PIR_OP_MUL_OVF_S &&
                    ins->results[1] != PIR_INVALID_ID && ins->results[1] < ctx->nvals) {
                    gvn_narrow_range(ctx, ins->results[1], 8u, 0, 0);
                }
            }
        }
    } else if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0;
        uint64_t c = 0u;
        if (gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi) &&
            get_int_const(ctx, ins->operands[1], dbits, &c) &&
            c < (uint64_t)dbits) {
            if (c == 0u) {
                gvn_narrow_range(ctx, res, dbits, alo, ahi);
            } else {
                uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
                bool lo_ok = (alo >= 0) ? ((uint64_t)alo <= ((uint64_t)smax >> c))
                                        : ((UINT64_C(0) - (uint64_t)alo) <= (neg_lim >> c));
                bool hi_ok = (ahi >= 0) ? ((uint64_t)ahi <= ((uint64_t)smax >> c))
                                        : ((UINT64_C(0) - (uint64_t)ahi) <= (neg_lim >> c));
                if (lo_ok && hi_ok) {
                    int64_t rlo = (alo >= 0)
                        ? (int64_t)((uint64_t)alo << c)
                        : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)alo) << c));
                    int64_t rhi = (ahi >= 0)
                        ? (int64_t)((uint64_t)ahi << c)
                        : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)ahi) << c));
                    if (rlo >= smin && rhi <= smax && rlo <= rhi) {
                        gvn_narrow_range(ctx, res, dbits, rlo, rhi);
                    }
                }
            }
        }
    } else if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
        uint64_t c = 0u;
        if (get_int_const(ctx, ins->operands[1], dbits, &c) && c < (uint64_t)dbits) {
            int64_t alo = smin, ahi = smax;
            bool ha = gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi);
            if (c == 0u) {
                if (ha) gvn_narrow_range(ctx, res, dbits, alo, ahi);
            } else {
                uint64_t mask = pir_mask_bits(dbits);
                if (ha && alo >= 0) {
                    gvn_narrow_range(ctx, res, dbits,
                                     (int64_t)((uint64_t)alo >> c),
                                     (int64_t)((uint64_t)ahi >> c));
                } else if (ha && ahi < 0) {
                    gvn_narrow_range(ctx, res, dbits,
                                     (int64_t)(((uint64_t)alo & mask) >> c),
                                     (int64_t)(((uint64_t)ahi & mask) >> c));
                } else {
                    gvn_narrow_range(ctx, res, dbits, 0, (int64_t)(mask >> c));
                }
            }
        }
    } else if (ins->op == PIR_OP_SAR && ins->operand_count == 2u) {
        uint64_t c = 0u;
        if (get_int_const(ctx, ins->operands[1], dbits, &c) && c < (uint64_t)dbits) {
            int64_t alo = smin, ahi = smax;
            gvn_get_srange(ctx, ins->operands[0], dbits, &alo, &ahi);
            gvn_narrow_range(ctx, res, dbits,
                             gvn_sar_i64(alo, (uint32_t)c),
                             gvn_sar_i64(ahi, (uint32_t)c));
        }
    } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
        int64_t rlo = smin, rhi = smax;
        if (gvn_eval_select_range(ctx, ins, dbits, true, &rlo, &rhi, 0)) {
            gvn_narrow_range(ctx, res, dbits, rlo, rhi);
        }
    } else if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        uint64_t c = 0u;
        bool c1 = get_int_const(ctx, ins->operands[1], dbits, &c);
        bool c0 = !c1 && get_int_const(ctx, ins->operands[0], dbits, &c);
        if ((c1 || c0) && c <= (uint64_t)smax) {
            int64_t rhi = (int64_t)c;
            int64_t xlo = smin, xhi = smax;
            if (gvn_get_srange(ctx, c1 ? ins->operands[0] : ins->operands[1],
                               dbits, &xlo, &xhi) &&
                xlo >= 0 && xhi < rhi) {
                rhi = xhi;
            }
            gvn_narrow_range(ctx, res, dbits, 0, rhi);
        }
    }
}

static bool gvn_resolve_rodata_ptr(const GvnCtx *ctx, PirOperand op,
                                   uint32_t *out_gid, uint64_t *out_off) {
    int64_t off = 0;
    for (int depth = 0; depth < 12; ++depth) {
        if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func) {
            int64_t total = 0;
            if (!gvn_safe_add_i64(op.u.sym.offset, off, &total) || total < 0) return false;
            uint32_t gid = pir_mod_find_global(ctx->mod, &op);
            if (gid == PIR_INVALID_ID || gid >= ctx->mod->globals.len) return false;
            const PirGlobal *g = &ctx->mod->globals.data[gid];
            if (g->seg != PIR_GSEG_RODATA ||
                g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK ||
                g->is_weak_extern || g->addrspace != 0u) {
                return false;
            }
            *out_gid = gid;
            *out_off = (uint64_t)total;
            return true;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals) return false;
        PirValueId v = op.u.val;
        for (int hop = 0; hop < 16 && v < ctx->nvals && ctx->alias[v] != PIR_INVALID_ID; ++hop) {
            v = ctx->alias[v];
        }
        if (v >= ctx->nvals) return false;
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &ctx->fn->insts.data[did];
        if ((d->op == PIR_OP_ADDR || d->op == PIR_OP_COPY) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            int64_t delta = 0;
            uint32_t obits = pir_scalar_int_bits(d->ty);
            if (pir_op_const_i64(ctx->fn, d->operands[1], &delta)) {
                /* resolved directly */
            } else if (obits > 0u && obits <= 64u) {
                uint64_t uc = 0u;
                if (!get_int_const(ctx, d->operands[1], obits, &uc)) return false;
                delta = pir_sext_bits(uc, obits);
            } else {
                return false;
            }
            if ((delta > 0 && off > INT64_MAX - delta) ||
                (delta < 0 && off < INT64_MIN - delta)) {
                return false;
            }
            off += delta;
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static bool gvn_eval_rodata_strlen(const GvnCtx *ctx, PirOperand ptr_op, uint64_t *out_len) {
    uint32_t gid = PIR_INVALID_ID;
    uint64_t start_off = 0u;
    if (!gvn_resolve_rodata_ptr(ctx, ptr_op, &gid, &start_off)) return false;
    const PirGlobal *g = &ctx->mod->globals.data[gid];
    uint8_t ptr_bytes = ctx->target ? ctx->target->ptr_bytes : 8u;
    if (g->is_zeroinit) {
        uint64_t gsz = pir_global_byte_size(g, ptr_bytes);
        if (start_off < gsz) {
            *out_len = 0u;
            return true;
        }
        return false;
    }
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < g->item_count; ++i) {
        const PirGlobalItem *it = &g->items[i];
        if (it->kind == PIR_GITEM_BYTES && it->bytes) {
            if (start_off < pos + it->len) {
                uint64_t k = (start_off > pos) ? (start_off - pos) : 0u;
                for (; k < it->len; ++k) {
                    if (it->bytes[k] == 0u) {
                        *out_len = (pos + k) - start_off;
                        return true;
                    }
                }
            }
            pos += it->len;
        } else if (it->kind == PIR_GITEM_ZERO) {
            if (it->len > 0u && start_off < pos + it->len) {
                uint64_t nul_at = (start_off > pos) ? start_off : pos;
                *out_len = nul_at - start_off;
                return true;
            }
            pos += it->len;
        } else {
            return false;
        }
    }
    return false;
}

static bool gvn_read_rodata_bytes(const GvnCtx *ctx, PirOperand ptr_op,
                                  uint8_t *dst, uint64_t len) {
    uint32_t gid = PIR_INVALID_ID;
    uint64_t start_off = 0u;
    if (!gvn_resolve_rodata_ptr(ctx, ptr_op, &gid, &start_off)) return false;
    const PirGlobal *g = &ctx->mod->globals.data[gid];
    uint8_t ptr_bytes = ctx->target ? ctx->target->ptr_bytes : 8u;
    if (g->is_zeroinit) {
        uint64_t gsz = pir_global_byte_size(g, ptr_bytes);
        if (start_off > gsz || len > gsz - start_off) return false;
        memset(dst, 0, (size_t)len);
        return true;
    }
    PirScalarType g_sc = PIR_SCALAR_VOID;
    if (g->has_type) {
        if (g->type.kind == PIR_TYPE_SCALAR) {
            g_sc = g->type.u.scalar;
        } else if (g->type.kind == PIR_TYPE_VECTOR) {
            g_sc = pir_vec_elem_scalar(g->type.u.vec);
        }
    }
    bool big_endian = (ctx->target && ctx->target->is_big_endian);
    uint64_t pos = 0u;
    uint64_t written = 0u;
    for (uint32_t i = 0u; i < g->item_count && written < len; ++i) {
        const PirGlobalItem *it = &g->items[i];
        uint64_t ilen = 0u;
        uint8_t sbuf[8];
        bool is_scalar_item = false;
        if (it->kind == PIR_GITEM_BYTES || it->kind == PIR_GITEM_ZERO) {
            ilen = it->len;
        } else if (it->kind == PIR_GITEM_INT || it->kind == PIR_GITEM_FLOAT) {
            PirScalarType sc = (it->item_scalar != PIR_SCALAR_VOID) ? it->item_scalar : g_sc;
            if (sc == PIR_SCALAR_VOID) {
                sc = (it->kind == PIR_GITEM_FLOAT) ? PIR_SCALAR_F64 : PIR_SCALAR_I8;
            }
            uint32_t sbits = pir_scalar_bits(sc, ptr_bytes);
            if (sbits == 0u || sbits > 64u || (sbits & 7u) != 0u) return false;
            ilen = sbits / 8u;
            uint64_t raw = 0u;
            if (it->kind == PIR_GITEM_FLOAT || pir_scalar_is_float(sc)) {
                raw = pir_gitem_float_bits(it, sc);
            } else {
                raw = it->int_neg ? (UINT64_C(0) - it->int_lo) : it->int_lo;
            }
            for (uint64_t bi = 0u; bi < ilen; ++bi) {
                uint32_t sh = (uint32_t)(big_endian ? ((ilen - 1u - bi) * 8u) : (bi * 8u));
                sbuf[bi] = (uint8_t)((raw >> sh) & 0xFFu);
            }
            is_scalar_item = true;
        } else {
            return false;
        }
        uint64_t item_end = pos + ilen;
        if (item_end > start_off + written) {
            uint64_t take_start = (start_off + written > pos) ? (start_off + written - pos) : 0u;
            uint64_t avail = ilen - take_start;
            uint64_t need = len - written;
            uint64_t n = avail < need ? avail : need;
            if (is_scalar_item) {
                memcpy(dst + written, sbuf + take_start, (size_t)n);
            } else if (it->kind == PIR_GITEM_BYTES) {
                if (!it->bytes) return false;
                memcpy(dst + written, it->bytes + take_start, (size_t)n);
            } else {
                memset(dst + written, 0, (size_t)n);
            }
            written += n;
        }
        pos = item_end;
    }
    return written == len;
}

static bool gvn_try_fold_rodata_load(GvnCtx *ctx, PirInst *ins) {
    if (!ins || ins->op != PIR_OP_LOAD || (ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
    if (ins->operand_count != 1u || ins->results[0] == PIR_INVALID_ID ||
        ins->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;

    uint32_t sz = 0u;
    bool is_fp = false;
    switch (ins->ty.u.scalar) {
        case PIR_SCALAR_I8:  sz = 1u; break;
        case PIR_SCALAR_I16: sz = 2u; break;
        case PIR_SCALAR_I32: sz = 4u; break;
        case PIR_SCALAR_I64: sz = 8u; break;
        case PIR_SCALAR_F32: sz = 4u; is_fp = true; break;
        case PIR_SCALAR_F64: sz = 8u; is_fp = true; break;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return false;
    }

    uint32_t gid = PIR_INVALID_ID;
    uint64_t start_off = 0u;
    bool resolved_const = gvn_resolve_rodata_ptr(ctx, ins->operands[0], &gid, &start_off);
    if (!resolved_const) {
        /* Dynamic-offset load from an all-zero .rodata global folds to 0 when
         * range analysis proves the byte range [base_off + idx, +sz) is in-bounds
         * and alignment is satisfied (e.g. BIAS_DATA[c] in depthwise_conv2d). */
        PirOperand pop = ins->operands[0];
        for (int hop = 0; hop < 4 && pop.kind == PIR_OPER_VAL && pop.u.val < ctx->nvals; ++hop) {
            PirValueId pv = resolve_alias(ctx, pop.u.val);
            PirInstId pdid = ctx->fn->values.data[pv].def_inst;
            if (pdid == PIR_INVALID_ID) break;
            const PirInst *pd = &ctx->fn->insts.data[pdid];
            if (pd->op == PIR_OP_COPY && pd->operand_count == 1u) {
                pop = pd->operands[0];
                continue;
            }
            if (pd->op == PIR_OP_PTR_ADD && pd->operand_count == 2u) {
                uint32_t zgid = PIR_INVALID_ID;
                uint64_t zoff = 0u;
                if (!gvn_resolve_rodata_ptr(ctx, pd->operands[0], &zgid, &zoff)) break;
                const PirGlobal *zg = &ctx->mod->globals.data[zgid];
                if (!pir_global_is_all_zero(zg)) break;
                uint8_t ptr_b = ctx->target ? ctx->target->ptr_bytes : 8u;
                uint64_t gsz = pir_global_byte_size(zg, ptr_b);
                uint32_t ibits = pir_scalar_int_bits(pd->operands[1].type);
                int64_t ilo = 0, ihi = 0;
                if (ibits == 0u || ibits > 64u || zoff > gsz || (uint64_t)sz > gsz - zoff ||
                    !gvn_get_srange(ctx, pd->operands[1], ibits, &ilo, &ihi) ||
                    ilo < 0 || (uint64_t)ihi > gsz - zoff - (uint64_t)sz) {
                    break;
                }
                if (ins->align > 1u) {
                    PirTypeLayout zgly;
                    memset(&zgly, 0, sizeof(zgly));
                    zgly.align = 1u;
                    if (zg->has_type && ctx->target) {
                        zgly = pir_type_layout(ctx->mod, ctx->target, zg->type);
                    }
                    uint32_t zga = zg->align ? zg->align : zgly.align;
                    uint64_t kz = gvn_known_zero_bits_op(ctx, pd->operands[1], ibits, 0);
                    if (zga < ins->align || (zoff % (uint64_t)ins->align) != 0u ||
                        (((uint64_t)(ins->align - 1u)) & ~kz) != 0u) {
                        break;
                    }
                }
                ins->op            = PIR_OP_CONST;
                ins->flags         = PIR_FLAG_NONE;
                ins->align         = 0u;
                ins->operand_count = 1u;
                ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                PirValueId zres = ins->results[0];
                if (is_fp) {
                    ins->operands[0] = make_float_imm(0u, ins->ty);
                    if (zres < ctx->nvals) {
                        ctx->consts[zres].is_float = true;
                        ctx->consts[zres].fbits    = 0u;
                    }
                } else {
                    ins->operands[0] = pir_op_imm_i(0u, false, ins->ty);
                    if (zres < ctx->nvals) {
                        ctx->consts[zres].is_int = true;
                        ctx->consts[zres].bits   = 0u;
                        if (ctx->aggressive) {
                            gvn_narrow_range(ctx, zres, sz * 8u, 0, 0);
                        }
                    }
                }
                return true;
            }
            break;
        }
        return false;
    }
    const PirGlobal *g = &ctx->mod->globals.data[gid];

    /* Preserve potential alignment traps on strict/interpreter targets. */
    if (ins->align > 1u) {
        PirTypeLayout gly;
        memset(&gly, 0, sizeof(gly));
        gly.align = 1u;
        if (g->has_type && ctx->target) {
            gly = pir_type_layout(ctx->mod, ctx->target, g->type);
        }
        uint32_t ga = g->align ? g->align : gly.align;
        if (ga < ins->align || (start_off % (uint64_t)ins->align) != 0u) {
            return false;
        }
    }

    uint8_t buf[8];
    memset(buf, 0, sizeof(buf));
    if (!gvn_read_rodata_bytes(ctx, ins->operands[0], buf, sz)) return false;

    bool is_be = (ctx->target && ctx->target->is_big_endian);
    uint64_t raw = 0u;
    if (is_be) {
        for (uint32_t k = 0u; k < sz; ++k) {
            raw = (raw << 8u) | (uint64_t)buf[k];
        }
    } else {
        for (uint32_t k = 0u; k < sz; ++k) {
            raw |= ((uint64_t)buf[k]) << (8u * k);
        }
    }

    ins->op            = PIR_OP_CONST;
    ins->flags         = PIR_FLAG_NONE;
    ins->align         = 0u;
    ins->operand_count = 1u;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    PirValueId res = ins->results[0];
    if (is_fp) {
        ins->operands[0] = make_float_imm(raw, ins->ty);
        if (res < ctx->nvals) {
            ctx->consts[res].is_float = true;
            ctx->consts[res].fbits    = raw;
        }
    } else {
        uint32_t dbits = sz * 8u;
        raw &= pir_mask_bits(dbits);
        ins->operands[0] = pir_op_imm_i(raw, false, ins->ty);
        if (res < ctx->nvals) {
            ctx->consts[res].is_int = true;
            ctx->consts[res].bits   = raw;
            if (ctx->aggressive) {
                int64_t sv = pir_sext_bits(raw, dbits);
                gvn_narrow_range(ctx, res, dbits, sv, sv);
            }
        }
    }
    return true;
}

static bool gvn_op_is_null_ptr(const GvnCtx *ctx, PirOperand op) {
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind == PIR_OPER_IMM_INT) {
            return op.u.imm_int.lo == 0u && op.u.imm_int.hi == 0u;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals) return false;
        PirValueId v = op.u.val;
        for (int hop = 0; hop < 16 && v < ctx->nvals && ctx->alias[v] != PIR_INVALID_ID; ++hop) {
            v = ctx->alias[v];
        }
        if (v >= ctx->nvals) return false;
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->operand_count != 1u) return false;
        if (d->op == PIR_OP_CONST) {
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   d->operands[0].u.imm_int.lo == 0u && d->operands[0].u.imm_int.hi == 0u;
        }
        if (d->op == PIR_OP_INTTOPTR) {
            if (d->operands[0].kind == PIR_OPER_IMM_INT) {
                return d->operands[0].u.imm_int.lo == 0u && d->operands[0].u.imm_int.hi == 0u;
            }
            uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
            if (sbits == 0u && d->operands[0].kind == PIR_OPER_VAL &&
                d->operands[0].u.val < ctx->fn->values.len) {
                sbits = pir_scalar_int_bits(ctx->fn->values.data[d->operands[0].u.val].type);
            }
            uint64_t c = 1u;
            return sbits > 0u && sbits <= 64u &&
                   get_int_const(ctx, d->operands[0], sbits, &c) && c == 0u;
        }
        if (d->op == PIR_OP_COPY || d->op == PIR_OP_BITCAST) {
            if (d->op == PIR_OP_BITCAST) {
                uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
                if (sbits == 0u && d->operands[0].kind == PIR_OPER_VAL &&
                    d->operands[0].u.val < ctx->fn->values.len) {
                    sbits = pir_scalar_int_bits(ctx->fn->values.data[d->operands[0].u.val].type);
                }
                if (sbits > 0u && sbits <= 64u) {
                    uint64_t c = 1u;
                    return get_int_const(ctx, d->operands[0], sbits, &c) && c == 0u;
                }
            }
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static bool gvn_op_is_known_nonnull_ptr(const GvnCtx *ctx, PirOperand op) {
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind == PIR_OPER_SYM && op.u.sym.offset == 0) {
            if (op.u.sym.is_func) {
                uint32_t fi = pir_mod_find_func(ctx->mod, &op);
                if (fi < ctx->mod->funcs.len) {
                    const PirFunction *f = &ctx->mod->funcs.data[fi];
                    return f->is_defined && f->linkage != PIR_LINK_WEAK && !f->is_weak_extern;
                }
                return false;
            }
            uint32_t gi = pir_mod_find_global(ctx->mod, &op);
            if (gi < ctx->mod->globals.len) {
                const PirGlobal *g = &ctx->mod->globals.data[gi];
                return g->linkage != PIR_LINK_EXTERN && g->linkage != PIR_LINK_WEAK &&
                       !g->is_weak_extern && g->seg != PIR_GSEG_TLS && g->addrspace == 0u;
            }
            return false;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals) return false;
        PirValueId v = op.u.val;
        for (int hop = 0; hop < 16 && v < ctx->nvals && ctx->alias[v] != PIR_INVALID_ID; ++hop) {
            v = ctx->alias[v];
        }
        if (v >= ctx->nvals) return false;
        if (ctx->nonnull && ctx->nonnull[v]) return true;
        PirInstId did = ctx->fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->op == PIR_OP_ALLOCA_PTR) {
            return true;
        }
        if ((d->op == PIR_OP_ADDR || d->op == PIR_OP_COPY) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static bool gvn_try_fold_ptr_null_cmp(GvnCtx *ctx, PirInst *ins) {
    if ((ins->op != PIR_OP_CMP_EQ && ins->op != PIR_OP_CMP_NE &&
         ins->op != PIR_OP_CMP_LT_U && ins->op != PIR_OP_CMP_LE_U &&
         ins->op != PIR_OP_CMP_GT_U && ins->op != PIR_OP_CMP_GE_U) ||
        ins->operand_count != 2u || ins->results[0] == PIR_INVALID_ID ||
        ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_PTR ||
        ins->ty.addrspace != 0u) {
        return false;
    }
    bool null0 = gvn_op_is_null_ptr(ctx, ins->operands[0]);
    bool null1 = gvn_op_is_null_ptr(ctx, ins->operands[1]);
    if (null0 && null1) {
        uint64_t cres = (ins->op == PIR_OP_CMP_EQ ||
                         ins->op == PIR_OP_CMP_LE_U ||
                         ins->op == PIR_OP_CMP_GE_U) ? 1u : 0u;
        rewrite_to_const_int(ctx, ins, cres, pir_type_scalar(PIR_SCALAR_I8));
        return true;
    }
    if (ins->op != PIR_OP_CMP_EQ && ins->op != PIR_OP_CMP_NE) {
        return false;
    }
    bool nonnull_vs_null =
        (gvn_op_is_known_nonnull_ptr(ctx, ins->operands[0]) && null1) ||
        (gvn_op_is_known_nonnull_ptr(ctx, ins->operands[1]) && null0);
    if (!nonnull_vs_null) return false;
    uint64_t cres = (ins->op == PIR_OP_CMP_NE) ? 1u : 0u;
    rewrite_to_const_int(ctx, ins, cres, pir_type_scalar(PIR_SCALAR_I8));
    return true;
}

static const PirInst *gvn_def_inst_op(GvnCtx *ctx, PirOperand op) {
    if (op.kind != PIR_OPER_VAL) return NULL;
    PirValueId v = resolve_alias(ctx, op.u.val);
    if (v >= ctx->fn->values.len) return NULL;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return NULL;
    return &ctx->fn->insts.data[did];
}

static bool gvn_op_same_val(GvnCtx *ctx, PirOperand a, PirOperand b) {
    if (a.kind != PIR_OPER_VAL || b.kind != PIR_OPER_VAL) return false;
    return resolve_alias(ctx, a.u.val) == resolve_alias(ctx, b.u.val);
}

static bool gvn_match_bin_const64(GvnCtx *ctx, const PirInst *ins, PirOpcode op,
                                  uint64_t want_c, PirOperand *out_other) {
    if (!ins || ins->op != op || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64 ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint64_t c = 0u;
    if (get_int_const(ctx, ins->operands[1], 64u, &c) && c == want_c) {
        *out_other = ins->operands[0];
        return true;
    }
    if (op != PIR_OP_SHR && op != PIR_OP_SHL && op != PIR_OP_SUB &&
        get_int_const(ctx, ins->operands[0], 64u, &c) && c == want_c) {
        *out_other = ins->operands[1];
        return true;
    }
    return false;
}

/* Match (x & mask) + ((x >> sh) & mask) in either operand order. */
static bool gvn_match_swar_pair_add(GvnCtx *ctx, const PirInst *add_ins,
                                    uint64_t mask, uint64_t sh, PirOperand *out_x) {
    if (!add_ins || add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u ||
        add_ins->ty.kind != PIR_TYPE_SCALAR || add_ins->ty.u.scalar != PIR_SCALAR_I64 ||
        (add_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    for (int swap = 0; swap < 2; ++swap) {
        const PirInst *d0 = gvn_def_inst_op(ctx, add_ins->operands[swap]);
        const PirInst *d1 = gvn_def_inst_op(ctx, add_ins->operands[1 - swap]);
        PirOperand x0, s_op, x1;
        if (!gvn_match_bin_const64(ctx, d0, PIR_OP_AND, mask, &x0)) continue;
        if (!gvn_match_bin_const64(ctx, d1, PIR_OP_AND, mask, &s_op)) continue;
        const PirInst *dsh = gvn_def_inst_op(ctx, s_op);
        if (!gvn_match_bin_const64(ctx, dsh, PIR_OP_SHR, sh, &x1)) continue;
        if (gvn_op_same_val(ctx, x0, x1)) {
            *out_x = x0;
            return true;
        }
    }
    return false;
}

static uint64_t gvn_bitrev_lo_mask(uint32_t k, uint32_t bits) {
    static const uint64_t MASKS[6] = {
        UINT64_C(0x5555555555555555),
        UINT64_C(0x3333333333333333),
        UINT64_C(0x0F0F0F0F0F0F0F0F),
        UINT64_C(0x00FF00FF00FF00FF),
        UINT64_C(0x0000FFFF0000FFFF),
        UINT64_C(0x00000000FFFFFFFF)
    };
    return MASKS[k] & pir_mask_bits(bits);
}

static bool gvn_match_and_const(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                uint64_t want_mask, PirOperand *out_x) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d || d->op != PIR_OP_AND || d->operand_count != 2u ||
        pir_scalar_int_bits(d->ty) != bits ||
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint64_t c = 0u;
    if (get_int_const(ctx, d->operands[1], bits, &c) && c == want_mask) {
        *out_x = d->operands[0];
        return true;
    }
    if (get_int_const(ctx, d->operands[0], bits, &c) && c == want_mask) {
        *out_x = d->operands[1];
        return true;
    }
    return false;
}

static bool gvn_match_swar_shl_half(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                    PirOperand *out_x, uint32_t *out_k) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d || d->operand_count != 2u || pir_scalar_int_bits(d->ty) != bits ||
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint32_t max_k = (bits == 64u) ? 5u : 4u;
    if (d->op == PIR_OP_SHL) {
        uint64_t sh = 0u;
        if (!get_int_const(ctx, d->operands[1], bits, &sh)) return false;
        for (uint32_t k = 0u; k <= max_k; ++k) {
            uint64_t s = UINT64_C(1) << k;
            if (sh != s) continue;
            uint64_t lo_m = gvn_bitrev_lo_mask(k, bits);
            PirOperand inner;
            if (gvn_match_and_const(ctx, d->operands[0], bits, lo_m, &inner)) {
                *out_x = inner;
                *out_k = k;
                return true;
            }
            if (k == max_k) {
                *out_x = d->operands[0];
                *out_k = k;
                return true;
            }
            return false;
        }
        return false;
    }
    if (d->op == PIR_OP_AND) {
        uint64_t cm = 0u;
        PirOperand sh_op;
        if (get_int_const(ctx, d->operands[1], bits, &cm)) {
            sh_op = d->operands[0];
        } else if (get_int_const(ctx, d->operands[0], bits, &cm)) {
            sh_op = d->operands[1];
        } else {
            return false;
        }
        const PirInst *dsh = gvn_def_inst_op(ctx, sh_op);
        if (!dsh || dsh->op != PIR_OP_SHL || dsh->operand_count != 2u ||
            pir_scalar_int_bits(dsh->ty) != bits ||
            (dsh->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            return false;
        }
        uint64_t sh = 0u;
        if (!get_int_const(ctx, dsh->operands[1], bits, &sh)) return false;
        uint64_t full = pir_mask_bits(bits);
        for (uint32_t k = 0u; k <= max_k; ++k) {
            uint64_t s = UINT64_C(1) << k;
            if (sh != s) continue;
            uint64_t hi_m = (~gvn_bitrev_lo_mask(k, bits)) & full;
            if (cm == hi_m) {
                *out_x = dsh->operands[0];
                *out_k = k;
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool gvn_match_swar_shr_half(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                    uint32_t k, PirOperand *out_x) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d || d->operand_count != 2u || pir_scalar_int_bits(d->ty) != bits ||
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint32_t max_k = (bits == 64u) ? 5u : 4u;
    uint64_t s = UINT64_C(1) << k;
    uint64_t full = pir_mask_bits(bits);
    uint64_t lo_m = gvn_bitrev_lo_mask(k, bits);
    uint64_t hi_m = (~lo_m) & full;
    if (d->op == PIR_OP_SHR) {
        uint64_t sh = 0u;
        if (!get_int_const(ctx, d->operands[1], bits, &sh) || sh != s) return false;
        PirOperand inner;
        if (gvn_match_and_const(ctx, d->operands[0], bits, hi_m, &inner)) {
            *out_x = inner;
            return true;
        }
        if (k == max_k) {
            *out_x = d->operands[0];
            return true;
        }
        return false;
    }
    if (d->op == PIR_OP_AND) {
        uint64_t cm = 0u;
        PirOperand sh_op;
        if (get_int_const(ctx, d->operands[1], bits, &cm)) {
            sh_op = d->operands[0];
        } else if (get_int_const(ctx, d->operands[0], bits, &cm)) {
            sh_op = d->operands[1];
        } else {
            return false;
        }
        if (cm != lo_m) return false;
        const PirInst *dsh = gvn_def_inst_op(ctx, sh_op);
        if (!dsh || (dsh->op != PIR_OP_SHR && dsh->op != PIR_OP_SAR) ||
            dsh->operand_count != 2u || pir_scalar_int_bits(dsh->ty) != bits ||
            (dsh->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            return false;
        }
        uint64_t sh = 0u;
        if (!get_int_const(ctx, dsh->operands[1], bits, &sh) || sh != s) return false;
        *out_x = dsh->operands[0];
        return true;
    }
    return false;
}

static bool gvn_match_bitrev_stage(GvnCtx *ctx, const PirInst *ins, uint32_t bits,
                                   PirOperand *out_src, uint32_t *out_stage_bits) {
    if (!ins || pir_scalar_int_bits(ins->ty) != bits ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    if (ins->op == PIR_OP_BSWAP && ins->operand_count == 1u) {
        *out_src        = ins->operands[0];
        *out_stage_bits = (bits == 64u) ? 0x38u : 0x18u;
        return true;
    }
    if ((ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR) && ins->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const(ctx, ins->operands[1], bits, &sh) &&
            (sh & (uint64_t)(bits - 1u)) == (uint64_t)(bits / 2u)) {
            *out_src        = ins->operands[0];
            *out_stage_bits = (bits == 64u) ? (1u << 5u) : (1u << 4u);
            return true;
        }
        return false;
    }
    if ((ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR || ins->op == PIR_OP_ADD) &&
        ins->operand_count == 2u) {
        for (int swap = 0; swap < 2; ++swap) {
            PirOperand xl, xr;
            uint32_t k = 0u;
            if (!gvn_match_swar_shl_half(ctx, ins->operands[swap], bits, &xl, &k)) continue;
            if (!gvn_match_swar_shr_half(ctx, ins->operands[1 - swap], bits, k, &xr)) continue;
            if (gvn_op_same_val(ctx, xl, xr)) {
                *out_src        = xl;
                *out_stage_bits = (1u << k);
                return true;
            }
        }
    }
    return false;
}

/* Recognize portable 32-bit and 64-bit SWAR bit-reversal sequences (any ordering of the
 * commuting bit-group swap stages, including BSWAP / half-width ROTL / ROTR) -> PIR_OP_BITREV
 * when the target natively lowers scalar BITREV (e.g. ARM64 rbit). */
static void gvn_try_fold_bitrev(GvnCtx *ctx, PirInst *ins) {
    if (!ctx->aggressive || !ctx->target || !ctx->target->caps.has_hw_bitrev) return;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return;
    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits != 32u && bits != 64u) return;
    uint32_t max_ib = (ctx->target->caps.max_int_bits > 0u)
                      ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (bits > max_ib) return;

    uint32_t want_mask = (bits == 64u) ? 0x3Fu : 0x1Fu;
    uint32_t seen_mask = 0u;
    PirOperand cur_op;
    uint32_t sb = 0u;
    if (!gvn_match_bitrev_stage(ctx, ins, bits, &cur_op, &sb)) return;
    seen_mask |= sb;

    while (seen_mask != want_mask) {
        const PirInst *prev = gvn_def_inst_op(ctx, cur_op);
        if (!prev || !pir_type_eq(prev->ty, ins->ty)) return;
        PirOperand next_op;
        uint32_t nsb = 0u;
        if (!gvn_match_bitrev_stage(ctx, prev, bits, &next_op, &nsb)) return;
        if ((seen_mask & nsb) != 0u) return;
        seen_mask |= nsb;
        cur_op = next_op;
    }

    if (cur_op.kind != PIR_OPER_VAL) return;
    cur_op.u.val = resolve_alias(ctx, cur_op.u.val);
    pir_op_strip_call_meta(&cur_op);
    cur_op.has_explicit_type = false;
    cur_op.type = ins->ty;

    ins->op            = PIR_OP_BITREV;
    ins->flags         = PIR_FLAG_NONE;
    ins->align         = 0u;
    ins->imm_u64       = 0u;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = cur_op;
    ins->operand_count = 1u;
    if (ctx->use_counts && cur_op.u.val < ctx->nvals) {
        ctx->use_counts[cur_op.u.val]++;
    }
    ctx->changed = true;
}

/* Recognize exact 4-step 64-bit SWAR popcnt -> PIR_OP_POPCNT (ARM64 NEON cnt). */
static void gvn_try_fold_o3_popcnt64(GvnCtx *ctx, PirInst *ins) {
    if (!ctx->aggressive || !ctx->target || !ctx->target->caps.has_hw_popcnt64) return;
    PirOperand prod_op;
    if (!gvn_match_bin_const64(ctx, ins, PIR_OP_SHR, 56u, &prod_op)) return;
    PirOperand x3_op;
    if (!gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, prod_op), PIR_OP_MUL,
                               UINT64_C(0x0101010101010101), &x3_op)) {
        return;
    }
    /* Step 3: ((x2 + (x2 >> 4)) & 0x0f0f...) OR ((x2 & 0x0f0f...) + ((x2 >> 4) & 0x0f0f...)). */
    PirOperand x2_op;
    bool got_x2 = false;
    const PirInst *dx3 = gvn_def_inst_op(ctx, x3_op);
    PirOperand add3_op;
    if (gvn_match_bin_const64(ctx, dx3, PIR_OP_AND, UINT64_C(0x0f0f0f0f0f0f0f0f), &add3_op)) {
        const PirInst *da3 = gvn_def_inst_op(ctx, add3_op);
        if (da3 && da3->op == PIR_OP_ADD && da3->operand_count == 2u &&
            da3->ty.kind == PIR_TYPE_SCALAR && da3->ty.u.scalar == PIR_SCALAR_I64 &&
            (da3->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            for (int swap = 0; swap < 2; ++swap) {
                PirOperand a = da3->operands[swap];
                PirOperand s_inner;
                if (gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, da3->operands[1 - swap]),
                                          PIR_OP_SHR, 4u, &s_inner) &&
                    gvn_op_same_val(ctx, a, s_inner)) {
                    x2_op = a;
                    got_x2 = true;
                    break;
                }
            }
        }
    } else if (gvn_match_swar_pair_add(ctx, dx3, UINT64_C(0x0f0f0f0f0f0f0f0f), 4u, &x2_op)) {
        got_x2 = true;
    }
    if (!got_x2) return;

    /* Step 2: (x1 & 0x3333...) + ((x1 >> 2) & 0x3333...). */
    PirOperand x1_op;
    if (!gvn_match_swar_pair_add(ctx, gvn_def_inst_op(ctx, x2_op),
                                 UINT64_C(0x3333333333333333), 2u, &x1_op)) {
        return;
    }

    /* Step 1: x - ((x >> 1) & 0x5555...) OR (x & 0x5555...) + ((x >> 1) & 0x5555...). */
    PirOperand x0_op;
    bool got_x0 = false;
    const PirInst *dx1 = gvn_def_inst_op(ctx, x1_op);
    if (dx1 && dx1->op == PIR_OP_SUB && dx1->operand_count == 2u &&
        dx1->ty.kind == PIR_TYPE_SCALAR && dx1->ty.u.scalar == PIR_SCALAR_I64 &&
        (dx1->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        PirOperand s1_op, x_inner;
        if (gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, dx1->operands[1]), PIR_OP_AND,
                                  UINT64_C(0x5555555555555555), &s1_op) &&
            gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, s1_op), PIR_OP_SHR, 1u, &x_inner) &&
            gvn_op_same_val(ctx, dx1->operands[0], x_inner)) {
            x0_op = dx1->operands[0];
            got_x0 = true;
        }
    } else if (gvn_match_swar_pair_add(ctx, dx1, UINT64_C(0x5555555555555555), 1u, &x0_op)) {
        got_x0 = true;
    }
    if (!got_x0 || x0_op.kind != PIR_OPER_VAL) return;

    x0_op.u.val        = resolve_alias(ctx, x0_op.u.val);
    ins->op            = PIR_OP_POPCNT;
    ins->flags         = PIR_FLAG_NONE;
    ins->operands[0]   = x0_op;
    ins->operand_count = 1u;
}

static bool gvn_cond_implies_val_nonzero(GvnCtx *ctx, PirOperand cond_op, bool is_true,
                                         PirValueId target_val, uint32_t bits, int depth) {
    if (depth > 4 || cond_op.kind != PIR_OPER_VAL) return false;
    PirValueId cv = resolve_alias(ctx, cond_op.u.val);
    if (is_true && cv == target_val) return true;
    const PirInst *d = gvn_def_inst_op(ctx, cond_op);
    if (!d) return false;
    if (d->op == PIR_OP_AND && is_true && d->operand_count == 2u) {
        return gvn_cond_implies_val_nonzero(ctx, d->operands[0], true, target_val, bits, depth + 1) ||
               gvn_cond_implies_val_nonzero(ctx, d->operands[1], true, target_val, bits, depth + 1);
    }
    if (d->op == PIR_OP_OR && !is_true && d->operand_count == 2u) {
        return gvn_cond_implies_val_nonzero(ctx, d->operands[0], false, target_val, bits, depth + 1) ||
               gvn_cond_implies_val_nonzero(ctx, d->operands[1], false, target_val, bits, depth + 1);
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
        return gvn_cond_implies_val_nonzero(ctx, d->operands[0], is_true, target_val, bits, depth + 1);
    }
    if (d->op == PIR_OP_XOR && d->operand_count == 2u) {
        uint32_t dbits = pir_scalar_int_bits(d->ty);
        if (dbits > 0u && dbits <= 64u) {
            uint64_t xc = 0u;
            PirOperand other;
            bool ok = false;
            if (get_int_const(ctx, d->operands[1], dbits, &xc) && xc == 1u) {
                other = d->operands[0]; ok = true;
            } else if (get_int_const(ctx, d->operands[0], dbits, &xc) && xc == 1u) {
                other = d->operands[1]; ok = true;
            }
            if (ok && other.kind == PIR_OPER_VAL) {
                uint64_t hi_mask = pir_mask_bits(dbits) & ~UINT64_C(1);
                if ((gvn_known_zero_bits_op(ctx, other, dbits, 0) & hi_mask) == hi_mask) {
                    return gvn_cond_implies_val_nonzero(ctx, other, !is_true, target_val, bits, depth + 1);
                }
            }
        }
        return false;
    }
    if (d->operand_count == 2u && pir_scalar_int_bits(d->ty) == bits) {
        PirOpcode cop = d->op;
        if (!is_true && !pir_cmp_invert(cop, &cop)) return false;
        uint64_t zc = 1u;
        if (cop == PIR_OP_CMP_NE) {
            if (d->operands[0].kind == PIR_OPER_VAL &&
                resolve_alias(ctx, d->operands[0].u.val) == target_val &&
                get_int_const(ctx, d->operands[1], bits, &zc) && zc == 0u) {
                return true;
            }
            if (d->operands[1].kind == PIR_OPER_VAL &&
                resolve_alias(ctx, d->operands[1].u.val) == target_val &&
                get_int_const(ctx, d->operands[0], bits, &zc) && zc == 0u) {
                return true;
            }
        } else if (cop == PIR_OP_CMP_GT_U) {
            if (d->operands[0].kind == PIR_OPER_VAL &&
                resolve_alias(ctx, d->operands[0].u.val) == target_val &&
                get_int_const(ctx, d->operands[1], bits, &zc) && zc == 0u) {
                return true;
            }
        } else if (cop == PIR_OP_CMP_LT_U) {
            if (d->operands[1].kind == PIR_OPER_VAL &&
                resolve_alias(ctx, d->operands[1].u.val) == target_val &&
                get_int_const(ctx, d->operands[0], bits, &zc) && zc == 0u) {
                return true;
            }
        }
    }
    return false;
}

static bool gvn_val_is_known_nonzero(GvnCtx *ctx, PirBlockId blk_id,
                                     PirOperand x_op, uint32_t bits) {
    int64_t lo = 0, hi = 0;
    if (gvn_get_srange(ctx, x_op, bits, &lo, &hi) && (lo > 0 || hi < 0)) {
        return true;
    }
    if (x_op.kind != PIR_OPER_VAL || !ctx->dom || !ctx->cfg) return false;
    PirValueId xv = resolve_alias(ctx, x_op.u.val);
    PirBlockId cur = blk_id;
    for (int step = 0; step < 12 && cur != 0u && cur < ctx->cfg->num_blocks; ++step) {
        PirBlockId idom = ctx->dom->idom[cur];
        if (idom == PIR_INVALID_ID || idom == cur || idom >= ctx->cfg->num_blocks) break;
        const PirBlockIdVec *preds = &ctx->cfg->preds[cur];
        bool saw_idom = false;
        bool edge_dom = (preds->len > 0u);
        for (uint32_t pi = 0u; pi < preds->len; ++pi) {
            PirBlockId p = preds->data[pi];
            if (p == idom) saw_idom = true;
            else if (p < ctx->cfg->num_blocks && ctx->cfg->reachable[p] &&
                     !pir_dom_dominates(ctx->dom, cur, p)) {
                edge_dom = false;
                break;
            }
        }
        if (saw_idom && edge_dom) {
            const PirBlock *ib = &ctx->fn->blocks.data[idom];
            if (ib->insts.len > 0u) {
                const PirInst *term = &ctx->fn->insts.data[ib->insts.data[ib->insts.len - 1u]];
                if (term->op == PIR_OP_BR && term->operand_count >= 1u &&
                    term->targets[0].target != term->targets[1].target) {
                    if (term->targets[0].target == cur &&
                        gvn_cond_implies_val_nonzero(ctx, term->operands[0], true, xv, bits, 0)) {
                        return true;
                    }
                    if (term->targets[1].target == cur &&
                        gvn_cond_implies_val_nonzero(ctx, term->operands[0], false, xv, bits, 0)) {
                        return true;
                    }
                }
            }
        }
        cur = idom;
    }
    return false;
}

/* Recognize portable SWAR trailing-zero-byte count (LZ4_NbCommonBytes) -> ctz [nonzero](x) >> 3:
 *   64-bit: shr(mul(and(xor(x, sub(x, 1)), 0x0101010101010100), 0x0101010101010101), 56)
 *   32-bit: shr(mul(and(xor(x, sub(x, 1)), 0x01010100),         0x01010101),         24)
 * For x != 0, result equals ctz(x) >> 3. For x == 0, SWAR yields (bits/8 - 1) (7 or 3),
 * which matches ctz(x | (1 << (bits - 8))) >> 3 exactly for ALL x! */
static void gvn_try_fold_swar_ctz_bytes(GvnCtx *ctx, PirBlockId blk_id,
                                        uint32_t *j_io, PirInstId iid) {
    if (!ctx->aggressive || !ctx->target || !ctx->target->caps.has_bitops) return;
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_SHR || ins->operand_count != 2u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        (ins->flags & PIR_FLAG_TRAP) != 0u || ins->ty.kind != PIR_TYPE_SCALAR) {
        return;
    }
    uint32_t bits = 0u;
    uint64_t want_sh = 0u, want_mult = 0u, want_mask = 0u;
    if (ins->ty.u.scalar == PIR_SCALAR_I64) {
        bits      = 64u;
        want_sh   = 56u;
        want_mult = UINT64_C(0x0101010101010101);
        want_mask = UINT64_C(0x0101010101010100);
    } else if (ins->ty.u.scalar == PIR_SCALAR_I32) {
        bits      = 32u;
        want_sh   = 24u;
        want_mult = UINT64_C(0x01010101);
        want_mask = UINT64_C(0x01010100);
    } else {
        return;
    }
    uint32_t max_ib = (ctx->target->caps.max_int_bits > 0u)
                      ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (bits > max_ib) return;

    uint64_t sh_c = 0u;
    if (!get_int_const(ctx, ins->operands[1], bits, &sh_c) || sh_c != want_sh) return;

    const PirInst *dmul = gvn_def_inst_op(ctx, ins->operands[0]);
    if (!dmul || dmul->op != PIR_OP_MUL || dmul->operand_count != 2u ||
        !pir_type_eq(dmul->ty, ins->ty) ||
        (dmul->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }
    uint64_t mc = 0u;
    PirOperand and_op;
    if (get_int_const(ctx, dmul->operands[1], bits, &mc) && mc == want_mult) {
        and_op = dmul->operands[0];
    } else if (get_int_const(ctx, dmul->operands[0], bits, &mc) && mc == want_mult) {
        and_op = dmul->operands[1];
    } else {
        return;
    }

    const PirInst *dand = gvn_def_inst_op(ctx, and_op);
    if (!dand || dand->op != PIR_OP_AND || dand->operand_count != 2u ||
        !pir_type_eq(dand->ty, ins->ty) ||
        (dand->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }
    uint64_t ac = 0u;
    PirOperand xor_op;
    if (get_int_const(ctx, dand->operands[1], bits, &ac) && ac == want_mask) {
        xor_op = dand->operands[0];
    } else if (get_int_const(ctx, dand->operands[0], bits, &ac) && ac == want_mask) {
        xor_op = dand->operands[1];
    } else {
        return;
    }

    const PirInst *dxor = gvn_def_inst_op(ctx, xor_op);
    if (!dxor || dxor->op != PIR_OP_XOR || dxor->operand_count != 2u ||
        !pir_type_eq(dxor->ty, ins->ty) ||
        (dxor->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }
    uint64_t full_mask = pir_mask_bits(bits);
    PirOperand x_op;
    memset(&x_op, 0, sizeof(x_op));
    bool matched = false;
    for (int swap = 0; swap < 2; ++swap) {
        PirOperand cand = dxor->operands[swap];
        const PirInst *dsub = gvn_def_inst_op(ctx, dxor->operands[1 - swap]);
        if (!dsub || dsub->operand_count != 2u || !pir_type_eq(dsub->ty, ins->ty) ||
            (dsub->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }
        uint64_t kc = 0u;
        if (dsub->op == PIR_OP_SUB &&
            gvn_op_same_val(ctx, dsub->operands[0], cand) &&
            get_int_const(ctx, dsub->operands[1], bits, &kc) && kc == 1u) {
            x_op = cand;
            matched = true;
            break;
        }
        if (dsub->op == PIR_OP_ADD) {
            if (gvn_op_same_val(ctx, dsub->operands[0], cand) &&
                get_int_const(ctx, dsub->operands[1], bits, &kc) && kc == full_mask) {
                x_op = cand;
                matched = true;
                break;
            }
            if (gvn_op_same_val(ctx, dsub->operands[1], cand) &&
                get_int_const(ctx, dsub->operands[0], bits, &kc) && kc == full_mask) {
                x_op = cand;
                matched = true;
                break;
            }
        }
    }
    if (!matched || x_op.kind != PIR_OPER_VAL) return;

    PirType ty = ins->ty;
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
    x_op.u.val = resolve_alias(ctx, x_op.u.val);
    pir_op_strip_call_meta(&x_op);
    x_op.has_explicit_type = false;
    x_op.type = ty;

    PirOperand ctz_in = x_op;
    if (!gvn_val_is_known_nonzero(ctx, blk_id, x_op, bits)) {
        PirValueId v_or = gvn_emit_bin_before(
            ctx, blk_id, j_io, PIR_OP_OR, ty, ty, PIR_FLAG_NONE,
            x_op, pir_op_imm_i(UINT64_C(1) << (bits - 8u), false, ty),
            sline, sloc, "tzor");
        ctz_in = pir_op_val(v_or, ty);
    }
    PirValueId v_ctz = pir_fn_new_val(ctx->mod, ctx->fn, "ctz", ty, blk_id, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst i_ctz = pir_make_inst(PIR_OP_CTZ, ty, sline, sloc);
    i_ctz.flags         = PIR_FLAG_NONZERO;
    i_ctz.operand_count = 1u;
    i_ctz.operands      = pir_alloc_ops(ctx->mod, 1u);
    i_ctz.operands[0]   = ctz_in;
    i_ctz.results[0]    = v_ctz;
    gvn_insert_inst_before(ctx, blk_id, j_io, i_ctz);

    ins = &ctx->fn->insts.data[iid];
    ins->op            = PIR_OP_SHR;
    ins->flags         = PIR_FLAG_NONE;
    ins->operands[0]   = pir_op_val(v_ctz, ty);
    ins->operands[1]   = pir_op_imm_i(3u, false, ty);
    if (ctx->use_counts && v_ctz < ctx->nvals) {
        ctx->use_counts[v_ctz]++;
    }
    ctx->changed = true;
}

static bool gvn_is_i64_notrap(const PirInst *ins, PirOpcode op) {
    return ins != NULL && ins->op == op && ins->operand_count == 2u &&
           ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64 &&
           (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u;
}

static bool gvn_op_is_i64(GvnCtx *ctx, PirOperand op) {
    PirType ty = op.type;
    if (op.kind == PIR_OPER_VAL) {
        PirValueId rv = resolve_alias(ctx, op.u.val);
        if (rv >= ctx->fn->values.len) return false;
        ty = ctx->fn->values.data[rv].type;
    }
    return ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I64;
}

static bool gvn_op_eq_val_or_const64(GvnCtx *ctx, PirOperand a, PirOperand b) {
    if (gvn_op_same_val(ctx, a, b)) return true;
    uint64_t ca = 0u, cb = 0u;
    return get_int_const(ctx, a, 64u, &ca) && get_int_const(ctx, b, 64u, &cb) && ca == cb;
}

/* Match unsigned low-32 zero-extended to i64: (x & 0xFFFFFFFF) or zext.i64(trunc.i32 x). */
static bool gvn_match_lo32_i64(GvnCtx *ctx, PirOperand op, PirOperand *out_x) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d) return false;
    if (gvn_match_bin_const64(ctx, d, PIR_OP_AND, UINT64_C(0xFFFFFFFF), out_x)) {
        return gvn_op_is_i64(ctx, *out_x);
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I64) {
        const PirInst *dt = gvn_def_inst_op(ctx, d->operands[0]);
        if (dt && dt->op == PIR_OP_TRUNC && dt->operand_count == 1u &&
            dt->ty.kind == PIR_TYPE_SCALAR && dt->ty.u.scalar == PIR_SCALAR_I32 &&
            gvn_op_is_i64(ctx, dt->operands[0])) {
            *out_x = dt->operands[0];
            return true;
        }
    }
    return false;
}

/* Match unsigned high-32 in i64: (x >> 32) or lo32(x >> 32). */
static bool gvn_match_hi32_i64(GvnCtx *ctx, PirOperand op, PirOperand *out_x) {
    PirOperand inner = op;
    PirOperand unw;
    if (gvn_match_lo32_i64(ctx, op, &unw)) {
        inner = unw;
    }
    return gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, inner), PIR_OP_SHR, 32u, out_x) &&
           gvn_op_is_i64(ctx, *out_x);
}

/* Verify that (lo_op, hi_op) are exact (x & 0xFFFFFFFF, x >> 32) halves of a single i64 x. */
static bool gvn_match_halves64(GvnCtx *ctx, PirOperand lo_op, PirOperand hi_op,
                               PirOperand *out_x) {
    PirOperand x_lo, x_hi;
    if (gvn_match_lo32_i64(ctx, lo_op, &x_lo) && gvn_match_hi32_i64(ctx, hi_op, &x_hi) &&
        gvn_op_same_val(ctx, x_lo, x_hi) && x_lo.kind == PIR_OPER_VAL) {
        *out_x = pir_op_val(resolve_alias(ctx, x_lo.u.val), pir_type_scalar(PIR_SCALAR_I64));
        return true;
    }
    uint64_t clo = 0u, chi = 0u;
    if (get_int_const(ctx, lo_op, 64u, &clo) && get_int_const(ctx, hi_op, 64u, &chi) &&
        (clo >> 32u) == 0u && (chi >> 32u) == 0u) {
        *out_x = pir_op_imm_i((chi << 32u) | clo, false, pir_type_scalar(PIR_SCALAR_I64));
        return true;
    }
    return false;
}

static bool gvn_is_mul64_of(GvnCtx *ctx, PirOperand prod_op, PirOperand x_op, PirOperand y_op) {
    const PirInst *d = gvn_def_inst_op(ctx, prod_op);
    if (!gvn_is_i64_notrap(d, PIR_OP_MUL)) return false;
    return (gvn_op_eq_val_or_const64(ctx, d->operands[0], x_op) &&
            gvn_op_eq_val_or_const64(ctx, d->operands[1], y_op)) ||
           (gvn_op_eq_val_or_const64(ctx, d->operands[0], y_op) &&
            gvn_op_eq_val_or_const64(ctx, d->operands[1], x_op));
}

/* Verify p00 = a0*b0, {px, py} = {a0*b1, a1*b0}, p11 = a1*b1 for exact i64 halves of (a, b). */
static bool gvn_match_four_prods64(GvnCtx *ctx, PirOperand p00_op, PirOperand px_op,
                                   PirOperand py_op, PirOperand p11_op,
                                   PirOperand *out_a, PirOperand *out_b) {
    const PirInst *d00 = gvn_def_inst_op(ctx, p00_op);
    const PirInst *d11 = gvn_def_inst_op(ctx, p11_op);
    if (!gvn_is_i64_notrap(d00, PIR_OP_MUL) || !gvn_is_i64_notrap(d11, PIR_OP_MUL)) return false;
    PirOperand u0 = d00->operands[0], v0 = d00->operands[1];
    PirOperand u1 = d11->operands[0], v1 = d11->operands[1];
    for (int pair = 0; pair < 2; ++pair) {
        PirOperand a0 = (pair == 0) ? u0 : v0;
        PirOperand b0 = (pair == 0) ? v0 : u0;
        PirOperand a1 = u1;
        PirOperand b1 = v1;
        PirOperand a_op, b_op;
        if (!gvn_match_halves64(ctx, a0, a1, &a_op)) continue;
        if (!gvn_match_halves64(ctx, b0, b1, &b_op)) continue;
        if ((gvn_is_mul64_of(ctx, px_op, a0, b1) && gvn_is_mul64_of(ctx, py_op, a1, b0)) ||
            (gvn_is_mul64_of(ctx, px_op, a1, b0) && gvn_is_mul64_of(ctx, py_op, a0, b1))) {
            *out_a = a_op;
            *out_b = b_op;
            return true;
        }
    }
    return false;
}

/* Verify p00 = a0*b0 and {px, py} = {a0*b1, a1*b0} (for low-64 schoolbook product a*b). */
static bool gvn_match_low_three_prods64(GvnCtx *ctx, PirOperand p00_op,
                                        PirOperand px_op, PirOperand py_op,
                                        PirOperand *out_a, PirOperand *out_b) {
    const PirInst *d00 = gvn_def_inst_op(ctx, p00_op);
    const PirInst *dpx = gvn_def_inst_op(ctx, px_op);
    const PirInst *dpy = gvn_def_inst_op(ctx, py_op);
    if (!gvn_is_i64_notrap(d00, PIR_OP_MUL) || !gvn_is_i64_notrap(dpx, PIR_OP_MUL) ||
        !gvn_is_i64_notrap(dpy, PIR_OP_MUL)) {
        return false;
    }
    PirOperand a0 = d00->operands[0];
    PirOperand b0 = d00->operands[1];
    for (int sw = 0; sw < 2; ++sw) {
        const PirInst *d01 = (sw == 0) ? dpx : dpy; /* candidate a0 * b1 */
        const PirInst *d10 = (sw == 0) ? dpy : dpx; /* candidate a1 * b0 */
        for (int ix = 0; ix < 2; ++ix) {
            if (!gvn_op_eq_val_or_const64(ctx, d01->operands[ix], a0)) continue;
            PirOperand b1 = d01->operands[1 - ix];
            PirOperand b_op;
            if (!gvn_match_halves64(ctx, b0, b1, &b_op)) continue;
            for (int iy = 0; iy < 2; ++iy) {
                if (!gvn_op_eq_val_or_const64(ctx, d10->operands[iy], b0)) continue;
                PirOperand a1 = d10->operands[1 - iy];
                PirOperand a_op;
                if (gvn_match_halves64(ctx, a0, a1, &a_op)) {
                    *out_a = a_op;
                    *out_b = b_op;
                    return true;
                }
            }
        }
    }
    return false;
}

/* Flatten non-trapping i64 ADD tree rooted at `op` into up to `max_terms` leaf operands. */
static uint32_t gvn_collect_add64_leaves(GvnCtx *ctx, PirOperand op,
                                         PirOperand *out, uint32_t max_terms) {
    PirOperand stk[8];
    uint32_t sp = 0u, nt = 0u;
    stk[sp++] = op;
    while (sp > 0u) {
        PirOperand cur = stk[--sp];
        const PirInst *d = gvn_def_inst_op(ctx, cur);
        if (gvn_is_i64_notrap(d, PIR_OP_ADD)) {
            if (nt + sp + 2u > max_terms) return 0u;
            stk[sp++] = d->operands[1];
            stk[sp++] = d->operands[0];
        } else {
            if (nt >= max_terms) return 0u;
            out[nt++] = cur;
        }
    }
    return nt;
}

/* Match X + hi32(p00) in either operand order. */
static bool gvn_match_add_mul_and_hi32(GvnCtx *ctx, PirOperand sum_op,
                                       PirOperand *out_x, PirOperand *out_p00) {
    const PirInst *d = gvn_def_inst_op(ctx, sum_op);
    if (!gvn_is_i64_notrap(d, PIR_OP_ADD)) return false;
    for (int sw = 0; sw < 2; ++sw) {
        PirOperand p00_cand;
        if (gvn_match_hi32_i64(ctx, d->operands[sw], &p00_cand) &&
            gvn_is_i64_notrap(gvn_def_inst_op(ctx, p00_cand), PIR_OP_MUL)) {
            *out_p00 = p00_cand;
            *out_x   = d->operands[1 - sw];
            return true;
        }
    }
    return false;
}

/* Unwrap optional zext/sext from i8 comparison result to i64. */
static const PirInst *gvn_unwrap_cmp_i8(GvnCtx *ctx, PirOperand op) {
    for (int depth = 0; depth < 3; ++depth) {
        const PirInst *d = gvn_def_inst_op(ctx, op);
        if (!d) return NULL;
        if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U && d->operand_count == 2u) {
            return d;
        }
        if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        return NULL;
    }
    return NULL;
}

/* Match unsigned add carry shifted by 32: ((sum <u opA) ? (1ULL << 32) : 0) or with opB. */
static bool gvn_match_add_carry_hi32(GvnCtx *ctx, PirOperand carry_op,
                                     PirOperand sum_op, PirOperand op_a, PirOperand op_b) {
    const PirInst *d = gvn_def_inst_op(ctx, carry_op);
    if (!d || d->ty.kind != PIR_TYPE_SCALAR || d->ty.u.scalar != PIR_SCALAR_I64 ||
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    const PirInst *cmp = NULL;
    bool invert = false;
    PirOperand bit_op;
    if (gvn_match_bin_const64(ctx, d, PIR_OP_SHL, 32u, &bit_op) ||
        gvn_match_bin_const64(ctx, d, PIR_OP_MUL, UINT64_C(1) << 32u, &bit_op)) {
        cmp = gvn_unwrap_cmp_i8(ctx, bit_op);
    } else if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t ct = 0u, cf = 0u;
        if (get_int_const(ctx, d->operands[1], 64u, &ct) &&
            get_int_const(ctx, d->operands[2], 64u, &cf)) {
            if (ct == (UINT64_C(1) << 32u) && cf == 0u) {
                cmp = gvn_unwrap_cmp_i8(ctx, d->operands[0]);
            } else if (ct == 0u && cf == (UINT64_C(1) << 32u)) {
                cmp = gvn_unwrap_cmp_i8(ctx, d->operands[0]);
                invert = true;
            }
        }
    }
    if (!cmp || cmp->ty.kind != PIR_TYPE_SCALAR || cmp->ty.u.scalar != PIR_SCALAR_I64) {
        return false;
    }
    PirOpcode want_lt = invert ? PIR_OP_CMP_GE_U : PIR_OP_CMP_LT_U;
    PirOpcode want_gt = invert ? PIR_OP_CMP_LE_U : PIR_OP_CMP_GT_U;
    if (cmp->op == want_lt && gvn_op_same_val(ctx, cmp->operands[0], sum_op) &&
        (gvn_op_same_val(ctx, cmp->operands[1], op_a) ||
         gvn_op_same_val(ctx, cmp->operands[1], op_b))) {
        return true;
    }
    if (cmp->op == want_gt && gvn_op_same_val(ctx, cmp->operands[1], sum_op) &&
        (gvn_op_same_val(ctx, cmp->operands[0], op_a) ||
         gvn_op_same_val(ctx, cmp->operands[0], op_b))) {
        return true;
    }
    return false;
}

static PirOperand gvn_materialize_i64_op(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io,
                                         PirOperand op, uint32_t sline, uint32_t sloc) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    if (op.kind == PIR_OPER_VAL) {
        return pir_op_val(resolve_alias(ctx, op.u.val), i64_ty);
    }
    PirOperand imm = pir_op_imm_i(op.u.imm_int.lo, false, i64_ty);
    PirInst c_probe = pir_make_inst(PIR_OP_CONST, i64_ty, sline, sloc);
    c_probe.operand_count = 1u;
    PirValueId cv = gvn_lookup_expr(ctx, &c_probe, &imm);
    if (cv == PIR_INVALID_ID) {
        cv = gvn_emit_const_before(ctx, blk_id, j_io, i64_ty, imm.u.imm_int.lo, sline, sloc, "mwc");
        gvn_insert_entry(ctx, &c_probe, &imm, cv);
    }
    return pir_op_val(cv, i64_ty);
}

/* Match schoolbook 64x64->128 high-half sum `ins` -> exact operands (out_a, out_b). */
static bool gvn_match_schoolbook_mul128_hi(GvnCtx *ctx, const PirInst *ins,
                                           PirOperand *out_a, PirOperand *out_b) {
    if (!gvn_is_i64_notrap(ins, PIR_OP_ADD)) return false;
    PirOperand terms[4];
    uint32_t nt = gvn_collect_add64_leaves(ctx, pir_op_val(ins->results[0], ins->ty), terms, 4u);
    if (nt != 3u && nt != 4u) return false;

    if (nt == 3u) {
        for (uint32_t pi = 0u; pi < 3u; ++pi) {
            PirOperand p11_op = terms[pi];
            if (!gvn_is_i64_notrap(gvn_def_inst_op(ctx, p11_op), PIR_OP_MUL)) continue;
            PirOperand u = terms[(pi + 1u) % 3u];
            PirOperand v = terms[(pi + 2u) % 3u];

            /* Idioms A & B: p11 + hi32(s1) + hi32(s2). */
            PirOperand s1, s2;
            if (gvn_match_hi32_i64(ctx, u, &s1) && gvn_match_hi32_i64(ctx, v, &s2)) {
                for (int sw = 0; sw < 2; ++sw) {
                    PirOperand t1 = (sw == 0) ? s1 : s2;
                    PirOperand t2 = (sw == 0) ? s2 : s1;

                    /* Idiom A (yyjson / Knuth):
                     *   t1 = X + hi32(p00),  t2 = Y + lo32(t1). */
                    const PirInst *dt2 = gvn_def_inst_op(ctx, t2);
                    if (gvn_is_i64_notrap(dt2, PIR_OP_ADD)) {
                        for (int k = 0; k < 2; ++k) {
                            PirOperand t1_chk;
                            if (gvn_match_lo32_i64(ctx, dt2->operands[k], &t1_chk) &&
                                gvn_op_same_val(ctx, t1_chk, t1)) {
                                PirOperand y_op = dt2->operands[1 - k];
                                PirOperand x_op, p00_op;
                                if (gvn_match_add_mul_and_hi32(ctx, t1, &x_op, &p00_op) &&
                                    gvn_match_four_prods64(ctx, p00_op, x_op, y_op, p11_op,
                                                           out_a, out_b)) {
                                    return true;
                                }
                            }
                        }
                    }

                    /* Idiom B (compact 3-term mid):
                     *   t1 = X,  t2 = Y + hi32(p00) + lo32(X). */
                    if (gvn_is_i64_notrap(gvn_def_inst_op(ctx, t1), PIR_OP_MUL)) {
                        PirOperand mterms[3];
                        if (gvn_collect_add64_leaves(ctx, t2, mterms, 3u) == 3u) {
                            for (uint32_t li = 0u; li < 3u; ++li) {
                                PirOperand x_chk;
                                if (!gvn_match_lo32_i64(ctx, mterms[li], &x_chk) ||
                                    !gvn_op_same_val(ctx, x_chk, t1)) {
                                    continue;
                                }
                                PirOperand m1 = mterms[(li + 1u) % 3u];
                                PirOperand m2 = mterms[(li + 2u) % 3u];
                                for (int mw = 0; mw < 2; ++mw) {
                                    PirOperand h_cand = (mw == 0) ? m1 : m2;
                                    PirOperand y_op   = (mw == 0) ? m2 : m1;
                                    PirOperand p00_op;
                                    if (gvn_match_hi32_i64(ctx, h_cand, &p00_op) &&
                                        gvn_match_four_prods64(ctx, p00_op, t1, y_op, p11_op,
                                                               out_a, out_b)) {
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            /* Idiom C (carry-compare):
             *   mid1 = X + hi32(p00), mid2 = Y + mid1,
             *   hi = p11 + hi32(mid2) + ((mid2 <u Y_or_mid1) << 32). */
            for (int sw = 0; sw < 2; ++sw) {
                PirOperand hi_t    = (sw == 0) ? u : v;
                PirOperand carry_t = (sw == 0) ? v : u;
                PirOperand mid2;
                if (!gvn_match_hi32_i64(ctx, hi_t, &mid2)) continue;
                const PirInst *dm2 = gvn_def_inst_op(ctx, mid2);
                if (!gvn_is_i64_notrap(dm2, PIR_OP_ADD)) continue;
                PirOperand ma = dm2->operands[0], mb = dm2->operands[1];
                if (!gvn_match_add_carry_hi32(ctx, carry_t, mid2, ma, mb)) continue;
                for (int mw = 0; mw < 2; ++mw) {
                    PirOperand mid1 = (mw == 0) ? ma : mb;
                    PirOperand y_op = (mw == 0) ? mb : ma;
                    PirOperand x_op, p00_op;
                    if (gvn_match_add_mul_and_hi32(ctx, mid1, &x_op, &p00_op) &&
                        gvn_match_four_prods64(ctx, p00_op, x_op, y_op, p11_op, out_a, out_b)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    /* nt == 4: Idiom D (split both cross-products):
     *   t = hi32(p00) + lo32(X) + lo32(Y),
     *   hi = p11 + hi32(X) + hi32(Y) + hi32(t). */
    for (uint32_t pi = 0u; pi < 4u; ++pi) {
        PirOperand p11_op = terms[pi];
        if (!gvn_is_i64_notrap(gvn_def_inst_op(ctx, p11_op), PIR_OP_MUL)) continue;
        PirOperand s[3];
        bool all_hi = true;
        uint32_t si = 0u;
        for (uint32_t k = 0u; k < 4u; ++k) {
            if (k == pi) continue;
            if (!gvn_match_hi32_i64(ctx, terms[k], &s[si++])) {
                all_hi = false;
                break;
            }
        }
        if (!all_hi) continue;
        for (uint32_t ti = 0u; ti < 3u; ++ti) {
            PirOperand t_op = s[ti];
            PirOperand x_op = s[(ti + 1u) % 3u];
            PirOperand y_op = s[(ti + 2u) % 3u];
            if (!gvn_is_i64_notrap(gvn_def_inst_op(ctx, x_op), PIR_OP_MUL) ||
                !gvn_is_i64_notrap(gvn_def_inst_op(ctx, y_op), PIR_OP_MUL)) {
                continue;
            }
            PirOperand mterms[3];
            if (gvn_collect_add64_leaves(ctx, t_op, mterms, 3u) != 3u) continue;
            for (uint32_t hi_i = 0u; hi_i < 3u; ++hi_i) {
                PirOperand p00_op;
                if (!gvn_match_hi32_i64(ctx, mterms[hi_i], &p00_op)) continue;
                PirOperand l1, l2;
                if (!gvn_match_lo32_i64(ctx, mterms[(hi_i + 1u) % 3u], &l1) ||
                    !gvn_match_lo32_i64(ctx, mterms[(hi_i + 2u) % 3u], &l2)) {
                    continue;
                }
                if (((gvn_op_same_val(ctx, l1, x_op) && gvn_op_same_val(ctx, l2, y_op)) ||
                     (gvn_op_same_val(ctx, l1, y_op) && gvn_op_same_val(ctx, l2, x_op))) &&
                    gvn_match_four_prods64(ctx, p00_op, x_op, y_op, p11_op, out_a, out_b)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Match schoolbook 64x64 low-half ((M << 32) | lo32(p00)) or ((M << 32) + lo32(p00)) -> a * b. */
static bool gvn_match_schoolbook_mul128_lo(GvnCtx *ctx, const PirInst *ins,
                                           PirOperand *out_a, PirOperand *out_b) {
    if (!gvn_is_i64_notrap(ins, PIR_OP_OR) && !gvn_is_i64_notrap(ins, PIR_OP_ADD)) return false;
    for (int sw = 0; sw < 2; ++sw) {
        PirOperand m_in, p00_op;
        if (!gvn_match_bin_const64(ctx, gvn_def_inst_op(ctx, ins->operands[sw]),
                                   PIR_OP_SHL, 32u, &m_in)) {
            continue;
        }
        if (!gvn_match_lo32_i64(ctx, ins->operands[1 - sw], &p00_op)) continue;
        if (!gvn_is_i64_notrap(gvn_def_inst_op(ctx, p00_op), PIR_OP_MUL)) continue;

        /* Unwrap optional lo32 on M (shifting left by 32 discards upper 32 bits). */
        PirOperand m_op = m_in;
        PirOperand m_unw;
        if (gvn_match_lo32_i64(ctx, m_in, &m_unw)) m_op = m_unw;

        /* Idiom A: M = Y + lo32(X + hi32(p00)). */
        const PirInst *dm = gvn_def_inst_op(ctx, m_op);
        if (gvn_is_i64_notrap(dm, PIR_OP_ADD)) {
            for (int k = 0; k < 2; ++k) {
                PirOperand m0_op;
                if (gvn_match_lo32_i64(ctx, dm->operands[k], &m0_op)) {
                    PirOperand y_op = dm->operands[1 - k];
                    PirOperand x_op, p00_chk;
                    if (gvn_match_add_mul_and_hi32(ctx, m0_op, &x_op, &p00_chk) &&
                        gvn_op_same_val(ctx, p00_chk, p00_op) &&
                        gvn_match_low_three_prods64(ctx, p00_op, x_op, y_op, out_a, out_b)) {
                        return true;
                    }
                }
            }
        }

        /* Idioms B / C / D: M is a 3-term sum of {hi32(p00), X_or_lo32(X), Y_or_lo32(Y)}. */
        PirOperand mterms[3];
        if (gvn_collect_add64_leaves(ctx, m_op, mterms, 3u) == 3u) {
            for (uint32_t hi_i = 0u; hi_i < 3u; ++hi_i) {
                PirOperand p00_chk;
                if (!gvn_match_hi32_i64(ctx, mterms[hi_i], &p00_chk) ||
                    !gvn_op_same_val(ctx, p00_chk, p00_op)) {
                    continue;
                }
                PirOperand t1 = mterms[(hi_i + 1u) % 3u];
                PirOperand t2 = mterms[(hi_i + 2u) % 3u];
                PirOperand u1, u2;
                if (gvn_match_lo32_i64(ctx, t1, &u1)) t1 = u1;
                if (gvn_match_lo32_i64(ctx, t2, &u2)) t2 = u2;
                if (gvn_match_low_three_prods64(ctx, p00_op, t1, t2, out_a, out_b)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Recognize portable schoolbook 64x64->128 unsigned multiplication -> PIR_OP_MUL_WIDE_U.i64
 * (hi half) and PIR_OP_MUL.i64 (lo half, CSE'd with mul_wide_u result 0).
 * Returns true if `ins` was aliased & neutralized (caller should break out of per-inst loop). */
static bool gvn_try_fold_schoolbook_mul128(GvnCtx *ctx, PirBlockId blk_id,
                                           uint32_t *j_io, PirInstId iid) {
    if (!ctx->aggressive || !ctx->target || ctx->target->ptr_bytes != 8u ||
        !ctx->target->caps.has_mul_wide) {
        return false;
    }
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64 ||
        ins->operand_count != 2u ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }

    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
    PirOperand a_op, b_op;

    if (ins->op == PIR_OP_ADD && gvn_match_schoolbook_mul128_hi(ctx, ins, &a_op, &b_op)) {
        PirValueId res = ins->results[0];
        a_op = gvn_materialize_i64_op(ctx, blk_id, j_io, a_op, sline, sloc);
        b_op = gvn_materialize_i64_op(ctx, blk_id, j_io, b_op, sline, sloc);

        PirOperand mw_canon[2] = { a_op, b_op };
        if (op_less(mw_canon[1], mw_canon[0])) {
            PirOperand tmp = mw_canon[0];
            mw_canon[0] = mw_canon[1];
            mw_canon[1] = tmp;
        }
        PirInst mw_probe = pir_make_inst(PIR_OP_MUL_WIDE_U, i64_ty, sline, sloc);
        mw_probe.operand_count = 2u;

        PirValueId vhi = PIR_INVALID_ID;
        const GvnEntry *ex = gvn_lookup_entry(ctx, &mw_probe, mw_canon);
        if (ex && ex->val_id2 != PIR_INVALID_ID) {
            vhi = resolve_alias(ctx, ex->val_id2);
        } else {
            PirValueId vlo = pir_fn_new_val(ctx->mod, ctx->fn, "mwl", i64_ty, blk_id, PIR_INVALID_ID, 0u);
            vhi            = pir_fn_new_val(ctx->mod, ctx->fn, "mwh", i64_ty, blk_id, PIR_INVALID_ID, 1u);
            gvn_grow_vals(ctx);
            PirInst mw = pir_make_inst(PIR_OP_MUL_WIDE_U, i64_ty, sline, sloc);
            mw.flags         = PIR_FLAG_NONE;
            mw.operand_count = 2u;
            mw.operands      = pir_alloc_ops(ctx->mod, 2u);
            mw.operands[0]   = mw_canon[0];
            mw.operands[1]   = mw_canon[1];
            mw.results[0]    = vlo;
            mw.results[1]    = vhi;
            mw.result_count  = 2u;
            gvn_insert_inst_before(ctx, blk_id, j_io, mw);
            gvn_insert_entry2(ctx, &mw_probe, mw_canon, vlo, vhi);

            PirInst mul_probe = pir_make_inst(PIR_OP_MUL, i64_ty, sline, sloc);
            mul_probe.operand_count = 2u;
            if (gvn_lookup_entry(ctx, &mul_probe, mw_canon) == NULL) {
                gvn_insert_entry(ctx, &mul_probe, mw_canon, vlo);
            }
        }
        ins = &ctx->fn->insts.data[iid];
        gvn_alias_and_neutralize(ctx, ins, res, vhi);
        return true;
    }

    if ((ins->op == PIR_OP_OR || ins->op == PIR_OP_ADD) &&
        gvn_match_schoolbook_mul128_lo(ctx, ins, &a_op, &b_op)) {
        a_op = gvn_materialize_i64_op(ctx, blk_id, j_io, a_op, sline, sloc);
        b_op = gvn_materialize_i64_op(ctx, blk_id, j_io, b_op, sline, sloc);
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_MUL;
        ins->flags         = PIR_FLAG_NONE;
        ins->operands      = pir_alloc_ops(ctx->mod, 2u);
        ins->operands[0]   = a_op;
        ins->operands[1]   = b_op;
        ins->operand_count = 2u;
        if (ctx->use_counts) {
            if (a_op.kind == PIR_OPER_VAL && a_op.u.val < ctx->nvals) ctx->use_counts[a_op.u.val]++;
            if (b_op.kind == PIR_OPER_VAL && b_op.u.val < ctx->nvals) ctx->use_counts[b_op.u.val]++;
        }
        ctx->changed = true;
        return false;
    }

    return false;
}

static bool gvn_match_or_shr32(GvnCtx *ctx, PirOperand op, uint64_t sh, PirOperand *out_in) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d || d->op != PIR_OP_OR || d->operand_count != 2u ||
        d->ty.kind != PIR_TYPE_SCALAR || d->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }
    for (int swap = 0; swap < 2; ++swap) {
        PirOperand a = d->operands[swap];
        const PirInst *dsh = gvn_def_inst_op(ctx, d->operands[1 - swap]);
        uint64_t c = 0u;
        if (dsh && dsh->op == PIR_OP_SHR && dsh->operand_count == 2u &&
            dsh->ty.kind == PIR_TYPE_SCALAR && dsh->ty.u.scalar == PIR_SCALAR_I32 &&
            (dsh->flags & PIR_FLAG_TRAP) == 0u &&
            get_int_const(ctx, dsh->operands[1], 32u, &c) && c == sh &&
            gvn_op_same_val(ctx, a, dsh->operands[0])) {
            *out_in = a;
            return true;
        }
    }
    return false;
}

static bool gvn_match_bitsmear32(GvnCtx *ctx, PirOperand op, PirOperand *out_x) {
    PirOperand t4, t3, t2, t1;
    return gvn_match_or_shr32(ctx, op, 16u, &t4) &&
           gvn_match_or_shr32(ctx, t4, 8u,  &t3) &&
           gvn_match_or_shr32(ctx, t3, 4u,  &t2) &&
           gvn_match_or_shr32(ctx, t2, 2u,  &t1) &&
           gvn_match_or_shr32(ctx, t1, 1u,  out_x);
}

static uint64_t gvn_read_tbl_entry(const uint8_t *raw, uint32_t idx, uint32_t elem_sz, bool is_be) {
    uint64_t val = 0u;
    const uint8_t *p = raw + (size_t)idx * (size_t)elem_sz;
    if (is_be) {
        for (uint32_t bi = 0u; bi < elem_sz; ++bi) {
            val = (val << 8u) | (uint64_t)p[bi];
        }
    } else {
        for (uint32_t bi = 0u; bi < elem_sz; ++bi) {
            val |= ((uint64_t)p[bi]) << (8u * bi);
        }
    }
    return val;
}

/* Emit conversion of `src_v` (width `src_bits`, type `src_ty`) into `ins` (result type `dst_ty`). */
static void gvn_rewrite_inst_convert_from(GvnCtx *ctx, PirInstId iid, PirValueId src_v,
                                          PirType src_ty, uint32_t src_bits,
                                          PirType dst_ty, uint32_t dst_bits) {
    PirInst *ins = &ctx->fn->insts.data[iid];
    ins->ty    = dst_ty;
    ins->flags = PIR_FLAG_NONE;
    ins->align = 0u;
    if (dst_bits == src_bits) {
        ins->op            = PIR_OP_COPY;
        ins->operands[0]   = pir_op_val(src_v, src_ty);
        ins->operand_count = 1u;
        gvn_set_alias(ctx, ins->results[0], src_v);
    } else if (dst_bits < src_bits) {
        ins->op            = PIR_OP_TRUNC;
        ins->operands[0]   = pir_op_val(src_v, src_ty);
        ins->operand_count = 1u;
    } else {
        ins->op            = PIR_OP_ZEXT;
        ins->operands[0]   = pir_op_val(src_v, src_ty);
        ins->operand_count = 1u;
    }
}

/* Recognize verified 64-bit / 32-bit DeBruijn CTZ and 32-bit bit-smear CLZ/highbit32
 * rodata table lookups -> hardware PIR_OP_CTZ / PIR_OP_CLZ when target->caps.has_bitops. */
static void gvn_try_fold_o3_debruijn_ctz64(GvnCtx *ctx, PirBlockId blk_id,
                                           uint32_t *j_io, PirInstId iid) {
    if (!ctx->aggressive || !ctx->target || !ctx->target->caps.has_bitops) {
        return;
    }
    PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_LOAD || ins->operand_count != 1u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        (ins->flags & PIR_FLAG_VOLATILE) != 0u || ins->ty.kind != PIR_TYPE_SCALAR) {
        return;
    }
    uint32_t elem_sz = 0u, elem_shift = 0u;
    switch (ins->ty.u.scalar) {
        case PIR_SCALAR_I8:  elem_sz = 1u; elem_shift = 0u; break;
        case PIR_SCALAR_I16: elem_sz = 2u; elem_shift = 1u; break;
        case PIR_SCALAR_I32: elem_sz = 4u; elem_shift = 2u; break;
        case PIR_SCALAR_I64: elem_sz = 8u; elem_shift = 3u; break;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_F32:
        case PIR_SCALAR_F64:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return;
    }
    uint32_t dst_bits = elem_sz * 8u;
    PirType dst_ty = ins->ty;

    const PirInst *dptr = gvn_def_inst_op(ctx, ins->operands[0]);
    if (!dptr || dptr->op != PIR_OP_PTR_ADD || dptr->operand_count != 2u) return;
    PirOperand base_op = dptr->operands[0];
    PirOperand idx_op  = dptr->operands[1];

    /* Unwrap optional zext/sext and element-size scaling (shl/mul by elem_sz). */
    const PirInst *didx = gvn_def_inst_op(ctx, idx_op);
    if (didx && (didx->op == PIR_OP_ZEXT || didx->op == PIR_OP_SEXT) && didx->operand_count == 1u) {
        idx_op = didx->operands[0];
        didx   = gvn_def_inst_op(ctx, idx_op);
    }
    if (elem_shift > 0u) {
        if (!didx || didx->operand_count != 2u ||
            (didx->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            return;
        }
        uint32_t sbits = pir_scalar_int_bits(didx->ty);
        if (sbits == 0u || sbits > 64u) return;
        uint64_t sc = 0u;
        if (didx->op == PIR_OP_SHL && get_int_const(ctx, didx->operands[1], sbits, &sc) &&
            sc == (uint64_t)elem_shift) {
            idx_op = didx->operands[0];
        } else if (didx->op == PIR_OP_MUL && get_int_const(ctx, didx->operands[1], sbits, &sc) &&
                   sc == (uint64_t)elem_sz) {
            idx_op = didx->operands[0];
        } else if (didx->op == PIR_OP_MUL && get_int_const(ctx, didx->operands[0], sbits, &sc) &&
                   sc == (uint64_t)elem_sz) {
            idx_op = didx->operands[1];
        } else {
            return;
        }
        didx = gvn_def_inst_op(ctx, idx_op);
        if (didx && (didx->op == PIR_OP_ZEXT || didx->op == PIR_OP_SEXT) && didx->operand_count == 1u) {
            idx_op = didx->operands[0];
            didx   = gvn_def_inst_op(ctx, idx_op);
        }
    }

    if (!didx || didx->op != PIR_OP_SHR || didx->operand_count != 2u ||
        (didx->flags & PIR_FLAG_TRAP) != 0u || didx->ty.kind != PIR_TYPE_SCALAR) {
        return;
    }
    uint32_t wbits = 0u;
    uint32_t want_sh = 0u;
    if (didx->ty.u.scalar == PIR_SCALAR_I64) {
        wbits   = 64u;
        want_sh = 58u;
    } else if (didx->ty.u.scalar == PIR_SCALAR_I32) {
        wbits   = 32u;
        want_sh = 27u;
    } else {
        return;
    }
    uint32_t max_ib = (ctx->target->caps.max_int_bits > 0u)
                      ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (wbits > max_ib) return;

    uint64_t sh_c = 0u;
    if (!get_int_const(ctx, didx->operands[1], wbits, &sh_c) || sh_c != (uint64_t)want_sh) {
        return;
    }
    PirOperand prod_op = didx->operands[0];
    const PirInst *dmul = gvn_def_inst_op(ctx, prod_op);
    if (!dmul || dmul->op != PIR_OP_MUL || dmul->operand_count != 2u ||
        !pir_type_eq(dmul->ty, didx->ty) ||
        (dmul->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }
    uint64_t mult = 0u;
    PirOperand arg_op;
    if (get_int_const(ctx, dmul->operands[1], wbits, &mult)) {
        arg_op = dmul->operands[0];
    } else if (get_int_const(ctx, dmul->operands[0], wbits, &mult)) {
        arg_op = dmul->operands[1];
    } else {
        return;
    }
    if (mult == 0u) return;

    /* Classify argument:
     *   kind 0 = CTZ:       arg = x & (0 - x) or x & neg(x)
     *   kind 1 = Smear:     arg = smear32(x)
     *   kind 2 = Smear + 1: arg = smear32(x) + 1 */
    int arg_kind = -1;
    PirOperand x_op;
    memset(&x_op, 0, sizeof(x_op));
    const PirInst *darg = gvn_def_inst_op(ctx, arg_op);
    if (darg && darg->op == PIR_OP_AND && darg->operand_count == 2u &&
        pir_type_eq(darg->ty, didx->ty)) {
        for (int swap = 0; swap < 2; ++swap) {
            PirOperand cand_x = darg->operands[swap];
            const PirInst *dneg = gvn_def_inst_op(ctx, darg->operands[1 - swap]);
            if (!dneg || !pir_type_eq(dneg->ty, didx->ty) ||
                (dneg->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                continue;
            }
            if (dneg->op == PIR_OP_NEG && dneg->operand_count == 1u &&
                gvn_op_same_val(ctx, cand_x, dneg->operands[0])) {
                x_op     = cand_x;
                arg_kind = 0;
                break;
            }
            uint64_t zc = 0u;
            if (dneg->op == PIR_OP_SUB && dneg->operand_count == 2u &&
                get_int_const(ctx, dneg->operands[0], wbits, &zc) && zc == 0u &&
                gvn_op_same_val(ctx, cand_x, dneg->operands[1])) {
                x_op     = cand_x;
                arg_kind = 0;
                break;
            }
        }
    }
    if (arg_kind < 0 && wbits == 32u) {
        if (gvn_match_bitsmear32(ctx, arg_op, &x_op)) {
            arg_kind = 1;
        } else if (darg && darg->op == PIR_OP_ADD && darg->operand_count == 2u &&
                   pir_type_eq(darg->ty, didx->ty) &&
                   (darg->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            uint64_t one_c = 0u;
            if (get_int_const(ctx, darg->operands[1], 32u, &one_c) && one_c == 1u &&
                gvn_match_bitsmear32(ctx, darg->operands[0], &x_op)) {
                arg_kind = 2;
            } else if (get_int_const(ctx, darg->operands[0], 32u, &one_c) && one_c == 1u &&
                       gvn_match_bitsmear32(ctx, darg->operands[1], &x_op)) {
                arg_kind = 2;
            }
        }
    }
    if (arg_kind < 0 || x_op.kind != PIR_OPER_VAL) return;

    /* Read and verify all W entries of the immutable rodata table against `mult`. */
    if (ins->align > 1u) {
        uint32_t gid = PIR_INVALID_ID;
        uint64_t start_off = 0u;
        if (!gvn_resolve_rodata_ptr(ctx, base_op, &gid, &start_off)) return;
        const PirGlobal *g = &ctx->mod->globals.data[gid];
        PirTypeLayout gly;
        memset(&gly, 0, sizeof(gly));
        gly.align = 1u;
        if (g->has_type && ctx->target) {
            gly = pir_type_layout(ctx->mod, ctx->target, g->type);
        }
        uint32_t ga = g->align ? g->align : gly.align;
        if (ga < ins->align || (start_off % (uint64_t)ins->align) != 0u ||
            (elem_sz % ins->align) != 0u) {
            return;
        }
    }
    uint8_t raw[512];
    uint64_t tbl_bytes = (uint64_t)wbits * (uint64_t)elem_sz;
    if (tbl_bytes > sizeof(raw)) return;
    if (!gvn_read_rodata_bytes(ctx, base_op, raw, tbl_bytes)) return;
    bool is_be = (ctx->target && ctx->target->is_big_endian);

    x_op.u.val = resolve_alias(ctx, x_op.u.val);
    PirType w_ty  = pir_type_scalar(wbits == 64u ? PIR_SCALAR_I64 : PIR_SCALAR_I32);
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
    x_op.type     = w_ty;
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;

    if (arg_kind == 0) {
        bool seen[64];
        memset(seen, 0, sizeof(seen));
        for (uint32_t bit = 0u; bit < wbits; ++bit) {
            uint64_t idx = (wbits == 64u)
                ? (((UINT64_C(1) << bit) * mult) >> 58u)
                : ((uint64_t)(((UINT32_C(1) << bit) * (uint32_t)mult) >> 27u));
            if (idx >= wbits || seen[idx]) return;
            uint64_t entry = gvn_read_tbl_entry(raw, (uint32_t)idx, elem_sz, is_be);
            if (entry != (uint64_t)bit) return;
            seen[idx] = true;
        }
        uint64_t zero_val = gvn_read_tbl_entry(raw, 0u, elem_sz, is_be);

        /* Emit flagless ctz.iW x (returns 0..W-1 for x!=0, W for x==0). */
        PirValueId v_ctz = pir_fn_new_val(ctx->mod, ctx->fn, "ctz", w_ty, blk_id, PIR_INVALID_ID, 0u);
        gvn_grow_vals(ctx);
        PirInst i_ctz = pir_make_inst(PIR_OP_CTZ, w_ty, sline, sloc);
        i_ctz.operand_count = 1u;
        i_ctz.operands      = pir_alloc_ops(ctx->mod, 1u);
        i_ctz.operands[0]   = x_op;
        i_ctz.results[0]    = v_ctz;
        gvn_insert_inst_before(ctx, blk_id, j_io, i_ctz);

        if (zero_val == 0u) {
            /* W & (W-1) == 0 == tbl[0], and (0..W-1) & (W-1) == 0..W-1: exact for all x. */
            if (dst_bits == wbits) {
                ins = &ctx->fn->insts.data[iid];
                ins->op            = PIR_OP_AND;
                ins->ty            = w_ty;
                ins->flags         = PIR_FLAG_NONE;
                ins->align         = 0u;
                ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                ins->operands[0]   = pir_op_val(v_ctz, w_ty);
                ins->operands[1]   = pir_op_imm_i((uint64_t)(wbits - 1u), false, w_ty);
                ins->operand_count = 2u;
                return;
            }
            PirValueId v_m = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_AND, w_ty, w_ty, PIR_FLAG_NONE,
                                                 pir_op_val(v_ctz, w_ty),
                                                 pir_op_imm_i((uint64_t)(wbits - 1u), false, w_ty),
                                                 sline, sloc, "ctzm");
            gvn_rewrite_inst_convert_from(ctx, iid, v_m, w_ty, wbits, dst_ty, dst_bits);
            return;
        }
        PirValueId v_conv = v_ctz;
        if (dst_bits < wbits) {
            v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_TRUNC, dst_ty,
                                        pir_op_val(v_ctz, w_ty), sline, sloc, "ctzt");
        } else if (dst_bits > wbits) {
            v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_ZEXT, dst_ty,
                                        pir_op_val(v_ctz, w_ty), sline, sloc, "ctzx");
        }
        PirValueId v_z = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_CMP_EQ, w_ty, i8_ty, PIR_FLAG_NONE,
                                             x_op, pir_op_imm_i(0u, false, w_ty),
                                             sline, sloc, "ctzz");
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_SELECT;
        ins->ty            = dst_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->align         = 0u;
        ins->operands      = pir_alloc_ops(ctx->mod, 3u);
        ins->operands[0]   = pir_op_val(v_z, i8_ty);
        ins->operands[1]   = pir_op_imm_i(zero_val & pir_mask_bits(dst_bits), false, dst_ty);
        ins->operands[2]   = pir_op_val(v_conv, dst_ty);
        ins->operand_count = 3u;
        return;
    }

    /* Bit-smear 32-bit DeBruijn CLZ / highbit32 verification. */
    uint32_t m32 = (uint32_t)mult;
    bool seen_hb[32];
    bool ok_highbit = true; /* tbl[idx] == bit (floor(log2(x)) = 31 - clz(x)) */
    bool ok_clz     = true; /* tbl[idx] == 31 - bit (clz(x)) */
    memset(seen_hb, 0, sizeof(seen_hb));
    for (uint32_t bit = 0u; bit < 32u; ++bit) {
        uint32_t smear = (bit == 31u) ? UINT32_C(0xFFFFFFFF) : ((UINT32_C(1) << (bit + 1u)) - 1u);
        uint32_t key   = (arg_kind == 2) ? (smear + 1u) : smear;
        uint32_t idx   = (uint32_t)((key * m32) >> 27u);
        if (idx >= 32u || seen_hb[idx]) return;
        seen_hb[idx] = true;
        uint64_t entry = gvn_read_tbl_entry(raw, idx, elem_sz, is_be);
        if (entry != (uint64_t)bit) ok_highbit = false;
        if (entry != (uint64_t)(31u - bit)) ok_clz = false;
    }
    if (!ok_highbit && !ok_clz) return;

    uint32_t zero_idx = (arg_kind == 2) ? (uint32_t)((UINT32_C(1) * m32) >> 27u) : 0u;
    uint64_t zero_val = gvn_read_tbl_entry(raw, zero_idx, elem_sz, is_be);

    if (ok_highbit) {
        if (zero_val == 0u) {
            /* sub(31, clz(x | 1)): exact for all uint32_t including 0; also lets
             * `31 - DeBruijnClz[...]` cancel via `31 - (31 - clz(x | 1)) -> clz(x | 1)`! */
            PirValueId v_or1 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR, w_ty, w_ty, PIR_FLAG_NONE,
                                                   x_op, pir_op_imm_i(1u, false, w_ty),
                                                   sline, sloc, "clzo");
            PirValueId v_clz = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, w_ty,
                                                  pir_op_val(v_or1, w_ty), sline, sloc, "clz");
            if (dst_bits == 32u) {
                ins = &ctx->fn->insts.data[iid];
                ins->op            = PIR_OP_SUB;
                ins->ty            = w_ty;
                ins->flags         = PIR_FLAG_NONE;
                ins->align         = 0u;
                ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                ins->operands[0]   = pir_op_imm_i(31u, false, w_ty);
                ins->operands[1]   = pir_op_val(v_clz, w_ty);
                ins->operand_count = 2u;
                return;
            }
            PirValueId v_hb = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, w_ty, w_ty, PIR_FLAG_NONE,
                                                  pir_op_imm_i(31u, false, w_ty),
                                                  pir_op_val(v_clz, w_ty), sline, sloc, "clzh");
            gvn_rewrite_inst_convert_from(ctx, iid, v_hb, w_ty, 32u, dst_ty, dst_bits);
            return;
        }
        PirValueId v_clz = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, w_ty, x_op, sline, sloc, "clz");
        PirValueId v_hb  = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_SUB, w_ty, w_ty, PIR_FLAG_NONE,
                                               pir_op_imm_i(31u, false, w_ty),
                                               pir_op_val(v_clz, w_ty), sline, sloc, "clzh");
        PirValueId v_conv = v_hb;
        if (dst_bits < 32u) {
            v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_TRUNC, dst_ty,
                                        pir_op_val(v_hb, w_ty), sline, sloc, "clzt");
        } else if (dst_bits > 32u) {
            v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_ZEXT, dst_ty,
                                        pir_op_val(v_hb, w_ty), sline, sloc, "clzx");
        }
        PirValueId v_z = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_CMP_EQ, w_ty, i8_ty, PIR_FLAG_NONE,
                                             x_op, pir_op_imm_i(0u, false, w_ty), sline, sloc, "clzz");
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_SELECT;
        ins->ty            = dst_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->align         = 0u;
        ins->operands      = pir_alloc_ops(ctx->mod, 3u);
        ins->operands[0]   = pir_op_val(v_z, i8_ty);
        ins->operands[1]   = pir_op_imm_i(zero_val & pir_mask_bits(dst_bits), false, dst_ty);
        ins->operands[2]   = pir_op_val(v_conv, dst_ty);
        ins->operand_count = 3u;
        return;
    }

    /* ok_clz: tbl[idx] == 31 - bit == clz(x) for x != 0. */
    if (zero_val == 31u || zero_val == 32u) {
        PirOperand clz_in = x_op;
        if (zero_val == 31u) {
            PirValueId v_or1 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR, w_ty, w_ty, PIR_FLAG_NONE,
                                                   x_op, pir_op_imm_i(1u, false, w_ty),
                                                   sline, sloc, "clzo");
            clz_in = pir_op_val(v_or1, w_ty);
        }
        if (dst_bits == 32u) {
            ins = &ctx->fn->insts.data[iid];
            ins->op            = PIR_OP_CLZ;
            ins->ty            = w_ty;
            ins->flags         = PIR_FLAG_NONE;
            ins->align         = 0u;
            ins->operands[0]   = clz_in;
            ins->operand_count = 1u;
            return;
        }
        PirValueId v_clz = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, w_ty, clz_in, sline, sloc, "clz");
        gvn_rewrite_inst_convert_from(ctx, iid, v_clz, w_ty, 32u, dst_ty, dst_bits);
        return;
    }
    PirValueId v_clz  = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, w_ty, x_op, sline, sloc, "clz");
    PirValueId v_conv = v_clz;
    if (dst_bits < 32u) {
        v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_TRUNC, dst_ty,
                                    pir_op_val(v_clz, w_ty), sline, sloc, "clzt");
    } else if (dst_bits > 32u) {
        v_conv = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_ZEXT, dst_ty,
                                    pir_op_val(v_clz, w_ty), sline, sloc, "clzx");
    }
    PirValueId v_z = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_CMP_EQ, w_ty, i8_ty, PIR_FLAG_NONE,
                                         x_op, pir_op_imm_i(0u, false, w_ty), sline, sloc, "clzz");
    ins = &ctx->fn->insts.data[iid];
    ins->op            = PIR_OP_SELECT;
    ins->ty            = dst_ty;
    ins->flags         = PIR_FLAG_NONE;
    ins->align         = 0u;
    ins->operands      = pir_alloc_ops(ctx->mod, 3u);
    ins->operands[0]   = pir_op_val(v_z, i8_ty);
    ins->operands[1]   = pir_op_imm_i(zero_val & pir_mask_bits(dst_bits), false, dst_ty);
    ins->operands[2]   = pir_op_val(v_conv, dst_ty);
    ins->operand_count = 3u;
}

/* =========================================================================
 * Portable 5-Stage Branchless 32-bit ilog2 / fls -> PIR_OP_CLZ Recognition
 * ========================================================================= */

static bool gvn_match_ilog_nonzero_i8(GvnCtx *ctx, PirOperand cond_op, PirOperand *out_v) {
    const PirInst *cd = gvn_def_inst_op(ctx, cond_op);
    if (!cd || cd->operand_count != 2u ||
        cd->ty.kind != PIR_TYPE_SCALAR || cd->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }
    uint64_t c = 0u;
    if (cd->op == PIR_OP_CMP_NE) {
        if (get_int_const(ctx, cd->operands[1], 32u, &c) && c == 0u) {
            *out_v = cd->operands[0];
            return true;
        }
        if (get_int_const(ctx, cd->operands[0], 32u, &c) && c == 0u) {
            *out_v = cd->operands[1];
            return true;
        }
    } else if (cd->op == PIR_OP_CMP_GT_U &&
               get_int_const(ctx, cd->operands[1], 32u, &c) && c == 0u) {
        *out_v = cd->operands[0];
        return true;
    } else if (cd->op == PIR_OP_CMP_LT_U &&
               get_int_const(ctx, cd->operands[0], 32u, &c) && c == 0u) {
        *out_v = cd->operands[1];
        return true;
    } else if (cd->op == PIR_OP_CMP_GE_U &&
               get_int_const(ctx, cd->operands[1], 32u, &c) && c == 1u) {
        *out_v = cd->operands[0];
        return true;
    } else if (cd->op == PIR_OP_CMP_LE_U &&
               get_int_const(ctx, cd->operands[0], 32u, &c) && c == 1u) {
        *out_v = cd->operands[1];
        return true;
    }
    return false;
}

static bool gvn_match_ilog_nonzero_i32(GvnCtx *ctx, PirOperand op, PirOperand v0) {
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (!d || d->ty.kind != PIR_TYPE_SCALAR || d->ty.u.scalar != PIR_SCALAR_I32) return false;
    PirOperand tested;
    memset(&tested, 0, sizeof(tested));
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        d->operands[0].type.u.scalar == PIR_SCALAR_I8) {
        return gvn_match_ilog_nonzero_i8(ctx, d->operands[0], &tested) &&
               gvn_op_same_val(ctx, tested, v0);
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t t_c = 0u, f_c = 0u;
        if (get_int_const(ctx, d->operands[1], 32u, &t_c) && t_c == 1u &&
            get_int_const(ctx, d->operands[2], 32u, &f_c) && f_c == 0u) {
            return gvn_match_ilog_nonzero_i8(ctx, d->operands[0], &tested) &&
                   gvn_op_same_val(ctx, tested, v0);
        }
    }
    return false;
}

static bool gvn_match_ilog_stage_test_i8(GvnCtx *ctx, PirOperand cond_op,
                                         uint32_t shift_amt, PirOperand *out_v) {
    const PirInst *cd = gvn_def_inst_op(ctx, cond_op);
    if (!cd || cd->operand_count != 2u ||
        cd->ty.kind != PIR_TYPE_SCALAR || cd->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }
    uint64_t lo_max      = (UINT64_C(1) << shift_amt) - 1u;
    uint64_t hi_min      = UINT64_C(1) << shift_amt;
    uint64_t hi_mask     = (lo_max << shift_amt) & UINT64_C(0xFFFFFFFF);
    uint64_t all_hi_mask = (UINT64_C(0xFFFFFFFF) << shift_amt) & UINT64_C(0xFFFFFFFF);
    uint64_t c = 0u;

    if (cd->op == PIR_OP_CMP_GT_U &&
        get_int_const(ctx, cd->operands[1], 32u, &c) && c == lo_max) {
        *out_v = cd->operands[0];
        return true;
    }
    if (cd->op == PIR_OP_CMP_LT_U &&
        get_int_const(ctx, cd->operands[0], 32u, &c) && c == lo_max) {
        *out_v = cd->operands[1];
        return true;
    }
    if (cd->op == PIR_OP_CMP_GE_U &&
        get_int_const(ctx, cd->operands[1], 32u, &c) && c == hi_min) {
        *out_v = cd->operands[0];
        return true;
    }
    if (cd->op == PIR_OP_CMP_LE_U &&
        get_int_const(ctx, cd->operands[0], 32u, &c) && c == hi_min) {
        *out_v = cd->operands[1];
        return true;
    }
    if (cd->op == PIR_OP_CMP_NE) {
        PirOperand x_op;
        memset(&x_op, 0, sizeof(x_op));
        bool has_z = false;
        if (get_int_const(ctx, cd->operands[1], 32u, &c) && c == 0u) {
            x_op  = cd->operands[0];
            has_z = true;
        } else if (get_int_const(ctx, cd->operands[0], 32u, &c) && c == 0u) {
            x_op  = cd->operands[1];
            has_z = true;
        }
        if (!has_z) return false;
        const PirInst *dx = gvn_def_inst_op(ctx, x_op);
        if (!dx || dx->operand_count != 2u ||
            dx->ty.kind != PIR_TYPE_SCALAR || dx->ty.u.scalar != PIR_SCALAR_I32) {
            return false;
        }
        if (dx->op == PIR_OP_AND) {
            uint64_t m = 0u;
            if (get_int_const(ctx, dx->operands[1], 32u, &m) &&
                (m == hi_mask || m == all_hi_mask)) {
                *out_v = dx->operands[0];
                return true;
            }
            if (get_int_const(ctx, dx->operands[0], 32u, &m) &&
                (m == hi_mask || m == all_hi_mask)) {
                *out_v = dx->operands[1];
                return true;
            }
        } else if (dx->op == PIR_OP_SHR && (dx->flags & PIR_FLAG_TRAP) == 0u) {
            uint64_t sh = 0u;
            if (get_int_const(ctx, dx->operands[1], 32u, &sh) && sh == (uint64_t)shift_amt) {
                *out_v = dx->operands[0];
                return true;
            }
        }
    }
    return false;
}

static bool gvn_match_ilog_stage_term(GvnCtx *ctx, PirOperand m_op,
                                      uint32_t stage_bit, PirOperand *out_v) {
    const PirInst *d = gvn_def_inst_op(ctx, m_op);
    if (!d || d->ty.kind != PIR_TYPE_SCALAR || d->ty.u.scalar != PIR_SCALAR_I32 ||
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint32_t shift_amt = 1u << stage_bit;
    if (stage_bit > 0u) {
        if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
            uint64_t t_c = 0u, f_c = 0u;
            if (get_int_const(ctx, d->operands[1], 32u, &t_c) && t_c == (uint64_t)shift_amt &&
                get_int_const(ctx, d->operands[2], 32u, &f_c) && f_c == 0u) {
                return gvn_match_ilog_stage_test_i8(ctx, d->operands[0], shift_amt, out_v);
            }
            return false;
        }
        PirOperand z_op;
        memset(&z_op, 0, sizeof(z_op));
        bool has_z = false;
        if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
            uint64_t sh = 0u;
            if (get_int_const(ctx, d->operands[1], 32u, &sh) && sh == (uint64_t)stage_bit) {
                z_op  = d->operands[0];
                has_z = true;
            }
        } else if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
            uint64_t sc = 0u;
            if (get_int_const(ctx, d->operands[1], 32u, &sc) && sc == (uint64_t)shift_amt) {
                z_op  = d->operands[0];
                has_z = true;
            } else if (get_int_const(ctx, d->operands[0], 32u, &sc) && sc == (uint64_t)shift_amt) {
                z_op  = d->operands[1];
                has_z = true;
            }
        }
        if (!has_z) return false;
        const PirInst *dz = gvn_def_inst_op(ctx, z_op);
        if (!dz) return false;
        if (dz->op == PIR_OP_ZEXT && dz->operand_count == 1u &&
            dz->operands[0].type.kind == PIR_TYPE_SCALAR &&
            dz->operands[0].type.u.scalar == PIR_SCALAR_I8) {
            return gvn_match_ilog_stage_test_i8(ctx, dz->operands[0], shift_amt, out_v);
        }
        if (dz->op == PIR_OP_SELECT && dz->operand_count == 3u) {
            uint64_t t_c = 0u, f_c = 0u;
            if (get_int_const(ctx, dz->operands[1], 32u, &t_c) && t_c == 1u &&
                get_int_const(ctx, dz->operands[2], 32u, &f_c) && f_c == 0u) {
                return gvn_match_ilog_stage_test_i8(ctx, dz->operands[0], shift_amt, out_v);
            }
        }
        return false;
    }

    /* stage_bit == 0 (shift_amt == 1) */
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        d->operands[0].type.u.scalar == PIR_SCALAR_I8) {
        return gvn_match_ilog_stage_test_i8(ctx, d->operands[0], 1u, out_v);
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t t_c = 0u, f_c = 0u;
        if (get_int_const(ctx, d->operands[1], 32u, &t_c) && t_c == 1u &&
            get_int_const(ctx, d->operands[2], 32u, &f_c) && f_c == 0u) {
            return gvn_match_ilog_stage_test_i8(ctx, d->operands[0], 1u, out_v);
        }
        return false;
    }
    if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const(ctx, d->operands[1], 32u, &sh) && sh == 1u) {
            *out_v = d->operands[0];
            return true;
        }
        return false;
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        PirOperand s_op;
        memset(&s_op, 0, sizeof(s_op));
        bool has_m = false;
        if (get_int_const(ctx, d->operands[1], 32u, &m) && m == 1u) {
            s_op  = d->operands[0];
            has_m = true;
        } else if (get_int_const(ctx, d->operands[0], 32u, &m) && m == 1u) {
            s_op  = d->operands[1];
            has_m = true;
        }
        if (has_m) {
            const PirInst *ds = gvn_def_inst_op(ctx, s_op);
            uint64_t sh = 0u;
            if (ds && ds->op == PIR_OP_SHR && ds->operand_count == 2u &&
                ds->ty.kind == PIR_TYPE_SCALAR && ds->ty.u.scalar == PIR_SCALAR_I32 &&
                (ds->flags & PIR_FLAG_TRAP) == 0u &&
                get_int_const(ctx, ds->operands[1], 32u, &sh) && sh == 1u) {
                *out_v = ds->operands[0];
                return true;
            }
        }
    }
    return false;
}

static bool gvn_ilog_is_shr_pair(GvnCtx *ctx, PirOperand dst_op,
                                 PirOperand src_op, PirOperand sh_op) {
    const PirInst *d = gvn_def_inst_op(ctx, dst_op);
    return d && d->op == PIR_OP_SHR && d->operand_count == 2u &&
           d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32 &&
           (d->flags & PIR_FLAG_TRAP) == 0u &&
           gvn_op_same_val(ctx, d->operands[0], src_op) &&
           gvn_op_same_val(ctx, d->operands[1], sh_op);
}

static bool gvn_flatten_ilog_terms(GvnCtx *ctx, PirOperand op, PirOperand *leaves,
                                   uint32_t *n_out, uint32_t max_n, uint32_t depth) {
    if (depth > 8u) return false;
    const PirInst *d = gvn_def_inst_op(ctx, op);
    if (d && (d->op == PIR_OP_OR || d->op == PIR_OP_ADD) && d->operand_count == 2u &&
        d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32 &&
        (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        return gvn_flatten_ilog_terms(ctx, d->operands[0], leaves, n_out, max_n, depth + 1u) &&
               gvn_flatten_ilog_terms(ctx, d->operands[1], leaves, n_out, max_n, depth + 1u);
    }
    if (*n_out >= max_n) return false;
    leaves[(*n_out)++] = op;
    return true;
}

/* Match stages 4, 3, 2, 1 (shifts 16, 8, 4, 2) among `leaves[0..n-1]`, verify their
 * chained shifts v[4] -> v[3] -> v[2] -> v[1], and return the single unused leaf index. */
static bool gvn_match_ilog_hi4_stages(GvnCtx *ctx, const PirOperand *leaves, uint32_t n,
                                      PirOperand m_ops[5], PirOperand v_ops[5],
                                      uint32_t *unused_idx_out) {
    if (n != 5u) return false;
    bool used[5] = { false, false, false, false, false };
    for (uint32_t sb = 4u; sb >= 1u; --sb) {
        bool found = false;
        for (uint32_t li = 0u; li < 5u; ++li) {
            if (used[li]) continue;
            PirOperand vo;
            memset(&vo, 0, sizeof(vo));
            if (gvn_match_ilog_stage_term(ctx, leaves[li], sb, &vo)) {
                if (sb < 4u && !gvn_ilog_is_shr_pair(ctx, vo, v_ops[sb + 1u], m_ops[sb + 1u])) {
                    continue;
                }
                used[li]  = true;
                m_ops[sb] = leaves[li];
                v_ops[sb] = vo;
                found     = true;
                break;
            }
        }
        if (!found) return false;
    }
    for (uint32_t li = 0u; li < 5u; ++li) {
        if (!used[li]) {
            *unused_idx_out = li;
            return true;
        }
    }
    return false;
}

/* Recognize portable 5-stage branchless 32-bit binary-search ilog2 / fls idioms
 * (e.g. Opus ec_ilog, (v > 0xFFFF) << 4 ... + v, ret | (v >> 1)) -> hardware PIR_OP_CLZ
 * when target->caps.has_bitops. */
static void gvn_try_fold_ilog32(GvnCtx *ctx, PirBlockId blk_id,
                                uint32_t *j_io, PirInstId iid) {
    if (!ctx->aggressive || !ctx->target || !ctx->target->caps.has_bitops) {
        return;
    }
    uint32_t max_ib = (ctx->target->caps.max_int_bits > 0u)
                      ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (max_ib < 32u) return;

    PirInst *ins = &ctx->fn->insts.data[iid];
    if ((ins->op != PIR_OP_ADD && ins->op != PIR_OP_OR) || ins->operand_count != 2u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I32 ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }

    PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
    PirOperand v0_op;
    memset(&v0_op, 0, sizeof(v0_op));
    int matched_kind = 0; /* 1 = ilog32 (32 - clz(v0)), 2 = fls32 (31 - clz(v0 | 1)) */

    /* Forms A & B (ilog32 == 32 - clz(v0)): root is ADD(disjoint_5, extra_bit0). */
    if (ins->op == PIR_OP_ADD) {
        for (uint32_t extra_side = 0u; extra_side < 2u && matched_kind == 0; ++extra_side) {
            PirOperand extra = ins->operands[extra_side];
            PirOperand other = ins->operands[1u - extra_side];
            PirOperand leaves[5];
            uint32_t n = 0u;
            if (!gvn_flatten_ilog_terms(ctx, other, leaves, &n, 5u, 0u) || n != 5u) {
                continue;
            }
            PirOperand m_ops[5], v_ops[5];
            memset(m_ops, 0, sizeof(m_ops));
            memset(v_ops, 0, sizeof(v_ops));
            uint32_t rem_idx = 0u;
            if (!gvn_match_ilog_hi4_stages(ctx, leaves, n, m_ops, v_ops, &rem_idx)) {
                continue;
            }
            PirOperand rem_leaf = leaves[rem_idx];

            /* Subcase A1 (Opus ec_ilog): extra == m0(v0), rem_leaf == (v4 != 0). */
            if (gvn_match_ilog_stage_term(ctx, extra, 0u, &v_ops[0]) &&
                gvn_ilog_is_shr_pair(ctx, v_ops[0], v_ops[1], m_ops[1]) &&
                gvn_match_ilog_nonzero_i32(ctx, rem_leaf, v_ops[4])) {
                v0_op        = v_ops[4];
                matched_kind = 1;
                break;
            }
            /* Subcase A2 & B: rem_leaf == m0(v0), extra == (v4 != 0) or shr(v0, m0). */
            if (gvn_match_ilog_stage_term(ctx, rem_leaf, 0u, &v_ops[0]) &&
                gvn_ilog_is_shr_pair(ctx, v_ops[0], v_ops[1], m_ops[1])) {
                m_ops[0] = rem_leaf;
                if (gvn_match_ilog_nonzero_i32(ctx, extra, v_ops[4]) ||
                    gvn_ilog_is_shr_pair(ctx, extra, v_ops[0], m_ops[0])) {
                    v0_op        = v_ops[4];
                    matched_kind = 1;
                    break;
                }
            }
        }
    }

    /* Form C (fls32 == 31 - clz(v0 | 1)): 5 mutually bit-disjoint stages {m4..m0}. */
    if (matched_kind == 0) {
        PirOperand leaves[5];
        uint32_t n = 0u;
        if (gvn_flatten_ilog_terms(ctx, ins->operands[0], leaves, &n, 5u, 0u) &&
            gvn_flatten_ilog_terms(ctx, ins->operands[1], leaves, &n, 5u, 0u) &&
            n == 5u) {
            PirOperand m_ops[5], v_ops[5];
            memset(m_ops, 0, sizeof(m_ops));
            memset(v_ops, 0, sizeof(v_ops));
            uint32_t rem_idx = 0u;
            if (gvn_match_ilog_hi4_stages(ctx, leaves, n, m_ops, v_ops, &rem_idx) &&
                gvn_match_ilog_stage_term(ctx, leaves[rem_idx], 0u, &v_ops[0]) &&
                gvn_ilog_is_shr_pair(ctx, v_ops[0], v_ops[1], m_ops[1])) {
                m_ops[0] = leaves[rem_idx];
                /* Do not prematurely rewrite the intermediate OR in ilog_gt if a later ADD
                 * in this block combines it with shr(v0, m0) or (v4 != 0) to form full ilog32. */
                bool feeds_full_ilog = false;
                PirValueId cur_res = ins->results[0];
                const PirBlock *blk = &ctx->fn->blocks.data[blk_id];
                for (uint32_t k = *j_io + 1u; k < blk->insts.len; ++k) {
                    const PirInst *nxt = &ctx->fn->insts.data[blk->insts.data[k]];
                    if (nxt->op != PIR_OP_ADD || nxt->operand_count != 2u ||
                        nxt->ty.kind != PIR_TYPE_SCALAR || nxt->ty.u.scalar != PIR_SCALAR_I32) {
                        continue;
                    }
                    for (uint32_t side = 0u; side < 2u; ++side) {
                        if (nxt->operands[side].kind == PIR_OPER_VAL &&
                            resolve_alias(ctx, nxt->operands[side].u.val) == cur_res) {
                            PirOperand partner = nxt->operands[1u - side];
                            if (gvn_ilog_is_shr_pair(ctx, partner, v_ops[0], m_ops[0]) ||
                                gvn_match_ilog_nonzero_i32(ctx, partner, v_ops[4])) {
                                feeds_full_ilog = true;
                                break;
                            }
                        }
                    }
                    if (feeds_full_ilog) break;
                }
                if (!feeds_full_ilog) {
                    v0_op        = v_ops[4];
                    matched_kind = 2;
                }
            }
        }
    }

    if (matched_kind == 0 || v0_op.kind != PIR_OPER_VAL || v0_op.u.val >= ctx->fn->values.len) {
        return;
    }
    v0_op.u.val = resolve_alias(ctx, v0_op.u.val);
    if (v0_op.u.val >= ctx->fn->values.len ||
        !pir_type_eq(ctx->fn->values.data[v0_op.u.val].type, i32_ty)) {
        return;
    }
    v0_op.type = i32_ty;
    uint32_t sline = ins->src_line, sloc = ins->loc_idx;

    if (matched_kind == 1) {
        /* Flagless clz.i32(0) == 32, so 32 - clz.i32(v0) is exact for all uint32_t including 0. */
        PirValueId v_clz = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, i32_ty, v0_op,
                                              sline, sloc, "ilog_clz");
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_SUB;
        ins->ty            = i32_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->operands      = pir_alloc_ops(ctx->mod, 2u);
        ins->operands[0]   = pir_op_imm_i(32u, false, i32_ty);
        ins->operands[1]   = pir_op_val(v_clz, i32_ty);
        ins->operand_count = 2u;
        ctx->changed       = true;
    } else {
        PirValueId v_or1 = gvn_emit_bin_before(ctx, blk_id, j_io, PIR_OP_OR, i32_ty, i32_ty,
                                               PIR_FLAG_NONE, v0_op, pir_op_imm_i(1u, false, i32_ty),
                                               sline, sloc, "fls_o");
        PirValueId v_clz = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_CLZ, i32_ty,
                                              pir_op_val(v_or1, i32_ty), sline, sloc, "fls_clz");
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_SUB;
        ins->ty            = i32_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->operands      = pir_alloc_ops(ctx->mod, 2u);
        ins->operands[0]   = pir_op_imm_i(31u, false, i32_ty);
        ins->operands[1]   = pir_op_val(v_clz, i32_ty);
        ins->operand_count = 2u;
        ctx->changed       = true;
    }
}

/* =========================================================================
 * Adjacent 2-Byte / 4-Byte Byte-Load Merging (LE & BE)
 * ========================================================================= */

typedef struct {
    PirPtrInfo base_pi;
    PirValueId idx_v;
    uint8_t    idx_ext;   /* 0 = none, 1 = sext, 2 = zext */
    uint16_t   addrspace;
    int64_t    total_off;
} GvnBytePtr;

typedef struct {
    PirInstId  ld_iid;
    PirOperand ptr_op;
    GvnBytePtr ptr;
    uint32_t   ld_align;
    uint8_t    byte_in_load;
    bool       present;
} GvnByteLane;

typedef struct {
    GvnByteLane lanes[4];
    PirInstId   ld_iids[4];
    uint32_t    nloads;
    uint8_t     lane_mask;
} GvnLoadMergeState;

static uint32_t gvn_val_align_pow2(GvnCtx *ctx, PirValueId v, uint32_t depth) {
    if (depth >= 4u) return 1u;
    v = resolve_alias(ctx, v);
    if (v >= ctx->fn->values.len) return 1u;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return 1u;
    const PirInst *d = &ctx->fn->insts.data[did];
    uint32_t bits = pir_scalar_int_bits(d->ty);
    if (bits == 0u || bits > 64u) return 1u;
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_COPY) &&
        d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
        return gvn_val_align_pow2(ctx, d->operands[0].u.val, depth + 1u);
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const(ctx, d->operands[1], bits, &sh) && sh > 0u && sh < (uint64_t)bits) {
            uint32_t s = (sh > 4u) ? 4u : (uint32_t)sh;
            return UINT32_C(1) << s;
        }
    } else if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        uint64_t c = 0u;
        if ((get_int_const(ctx, d->operands[1], bits, &c) ||
             get_int_const(ctx, d->operands[0], bits, &c)) && c != 0u) {
            uint64_t low = c & (UINT64_C(0) - c);
            return (low > 16u) ? 16u : (uint32_t)low;
        }
    } else if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        if (get_int_const(ctx, d->operands[1], bits, &m) ||
            get_int_const(ctx, d->operands[0], bits, &m)) {
            if ((m & 15u) == 0u) return 16u;
            if ((m & 7u) == 0u)  return 8u;
            if ((m & 3u) == 0u)  return 4u;
            if ((m & 1u) == 0u)  return 2u;
        }
    }
    return 1u;
}

static bool gvn_extract_idx_const_off(GvnCtx *ctx, PirOperand idx_op, uint32_t pbits,
                                      PirValueId *out_v, uint8_t *out_ext, int64_t *out_delta) {
    if (idx_op.kind != PIR_OPER_VAL) return false;
    PirValueId iv = resolve_alias(ctx, idx_op.u.val);
    if (iv >= ctx->fn->values.len) return false;

    uint8_t ext_kind = 0u;
    uint32_t ibits = pbits;
    PirValueId work_v = iv;

    PirInstId did = ctx->fn->values.data[iv].def_inst;
    if (did != PIR_INVALID_ID && did < ctx->fn->insts.len) {
        const PirInst *d = &ctx->fn->insts.data[did];
        if ((d->op == PIR_OP_SEXT || d->op == PIR_OP_ZEXT) &&
            d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
            uint32_t sb = pir_scalar_int_bits(d->operands[0].type);
            if (sb >= 8u && sb < pbits) {
                ext_kind = (d->op == PIR_OP_SEXT) ? 1u : 2u;
                ibits    = sb;
                work_v   = resolve_alias(ctx, d->operands[0].u.val);
                if (work_v >= ctx->fn->values.len) return false;
            }
        }
    }

    *out_v     = work_v;
    *out_ext   = ext_kind;
    *out_delta = 0;

    PirInstId wdid = ctx->fn->values.data[work_v].def_inst;
    if (wdid == PIR_INVALID_ID || wdid >= ctx->fn->insts.len) return true;
    const PirInst *wd = &ctx->fn->insts.data[wdid];
    if (wd->operand_count != 2u || pir_scalar_int_bits(wd->ty) != ibits) return true;
    if ((wd->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return true;

    PirOperand base_op;
    int64_t delta = 0;
    bool is_or = false;
    if (wd->op == PIR_OP_OR) {
        uint64_t c = 0u;
        if (wd->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, wd->operands[1], ibits, &c)) {
            base_op = wd->operands[0];
        } else if (wd->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, wd->operands[0], ibits, &c)) {
            base_op = wd->operands[1];
        } else {
            return true;
        }
        PirValueId bv = resolve_alias(ctx, base_op.u.val);
        uint32_t al = gvn_val_align_pow2(ctx, bv, 0u);
        if (c == 0u || c >= (uint64_t)al) return true;
        delta = (int64_t)c;
        is_or = true;
    } else if (wd->op == PIR_OP_ADD || wd->op == PIR_OP_SUB) {
        if (!gvn_extract_add_sub_const(ctx, wd, ibits, &base_op, &delta)) return true;
        if (base_op.kind != PIR_OPER_VAL) return true;
    } else {
        return true;
    }

    if (ext_kind != 0u && !is_or) {
        bool no_ovf = false;
        if (ext_kind == 1u) {
            if ((wd->flags & PIR_FLAG_UNSAFE_S) != 0u) {
                no_ovf = true;
            } else {
                int64_t lo = 0, hi = 0;
                int64_t nlo = 0, nhi = 0;
                if (gvn_get_srange(ctx, base_op, ibits, &lo, &hi) &&
                    gvn_safe_add_i64(lo, delta, &nlo) && gvn_safe_add_i64(hi, delta, &nhi) &&
                    nlo >= gvn_smin(ibits) && nhi <= gvn_smax(ibits)) {
                    no_ovf = true;
                }
            }
        } else {
            if ((wd->flags & PIR_FLAG_UNSAFE_U) != 0u &&
                ((wd->op == PIR_OP_ADD && delta > 0) || (wd->op == PIR_OP_SUB && delta < 0))) {
                no_ovf = true;
            } else if (delta > 0) {
                int64_t lo = 0, hi = 0;
                int64_t nhi = 0;
                if (gvn_get_srange(ctx, base_op, ibits, &lo, &hi) && lo >= 0 &&
                    gvn_safe_add_i64(hi, delta, &nhi) && nhi <= gvn_smax(ibits)) {
                    no_ovf = true;
                }
            }
        }
        if (!no_ovf) return true;
    }

    *out_v     = resolve_alias(ctx, base_op.u.val);
    *out_delta = delta;
    return true;
}

static bool gvn_decompose_byte_ptr(GvnCtx *ctx, PirOperand op, GvnBytePtr *out) {
    memset(out, 0, sizeof(*out));
    out->idx_v = PIR_INVALID_ID;
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    uint32_t pbits = (uint32_t)ptr_bytes * 8u;

    if (op.kind == PIR_OPER_VAL) {
        op.u.val = resolve_alias(ctx, op.u.val);
        if (op.u.val >= ctx->fn->values.len) return false;
        PirType pty = ctx->fn->values.data[op.u.val].type;
        if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) return false;
        out->addrspace = pty.addrspace;
    } else if (op.kind == PIR_OPER_SYM) {
        if (op.u.sym.is_func || !op.u.sym.name) return false;
        out->addrspace = pir_mod_global_addrspace(ctx->mod, &op);
    } else {
        return false;
    }

    PirPtrInfo pi = pir_alias_decompose(ctx->fn, op, ptr_bytes);
    if (pi.has_offset && (pi.kind != PIR_PTR_UNKNOWN || pi.obj_id != PIR_INVALID_ID)) {
        out->base_pi   = pi;
        out->total_off = pi.offset;
        return true;
    }

    PirOperand cur = op;
    int64_t peel_off = 0;
    PirValueId idx_v = PIR_INVALID_ID;
    uint8_t idx_ext  = 0u;

    for (uint32_t step = 0u; step < 8u; ++step) {
        if (cur.kind != PIR_OPER_VAL) break;
        PirValueId cv = resolve_alias(ctx, cur.u.val);
        if (cv >= ctx->fn->values.len) return false;
        PirInstId did = ctx->fn->values.data[cv].def_inst;
        if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) break;
        const PirInst *d = &ctx->fn->insts.data[did];
        if ((d->op == PIR_OP_COPY || d->op == PIR_OP_ADDR || pir_inst_is_ptr_bitcast(d)) &&
            d->operand_count >= 1u) {
            cur = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            uint32_t obits = pir_scalar_int_bits(d->ty);
            uint64_t raw_c = 0u;
            if (obits > 0u && get_int_const(ctx, d->operands[1], obits, &raw_c)) {
                int64_t k = pir_trunc_ptr_offset(pir_sext_bits(raw_c, obits), (uint32_t)ptr_bytes);
                if (!gvn_safe_add_i64(peel_off, k, &peel_off)) return false;
                cur = d->operands[0];
                continue;
            }
            if (idx_v == PIR_INVALID_ID && obits == pbits &&
                d->operands[1].kind == PIR_OPER_VAL) {
                int64_t delta = 0;
                if (!gvn_extract_idx_const_off(ctx, d->operands[1], pbits,
                                               &idx_v, &idx_ext, &delta)) {
                    return false;
                }
                if (!gvn_safe_add_i64(peel_off, delta, &peel_off)) return false;
                cur = d->operands[0];
                continue;
            }
        }
        break;
    }

    PirPtrInfo bpi = pir_alias_decompose(ctx->fn, cur, ptr_bytes);
    if (!bpi.has_offset || (bpi.kind == PIR_PTR_UNKNOWN && bpi.obj_id == PIR_INVALID_ID)) {
        if (cur.kind != PIR_OPER_VAL) return false;
        PirValueId cv = resolve_alias(ctx, cur.u.val);
        if (cv >= ctx->fn->values.len) return false;
        memset(&bpi, 0, sizeof(bpi));
        bpi.kind       = PIR_PTR_UNKNOWN;
        bpi.obj_id     = cv;
        bpi.has_offset = true;
        bpi.offset     = 0;
    }

    int64_t total_off = 0;
    if (!gvn_safe_add_i64(bpi.offset, peel_off, &total_off)) return false;
    out->base_pi   = bpi;
    out->idx_v     = idx_v;
    out->idx_ext   = idx_ext;
    out->total_off = total_off;
    return true;
}

static uint32_t gvn_byte_ptr_proven_align(GvnCtx *ctx, const GvnBytePtr *bp, uint32_t ld_align) {
    uint32_t proven = pir_is_pow2_u32(ld_align) ? ld_align : 1u;
    uint32_t base_align = 1u;
    if (bp->base_pi.kind == PIR_PTR_ALLOCA && bp->base_pi.obj_id < ctx->fn->insts.len) {
        const PirInst *ai = &ctx->fn->insts.data[bp->base_pi.obj_id];
        if ((ai->op == PIR_OP_ALLOCA_PTR || ai->op == PIR_OP_ALLOCA_DYN) &&
            pir_is_pow2_u32(ai->align)) {
            base_align = ai->align;
        }
    } else if (bp->base_pi.kind == PIR_PTR_GLOBAL && bp->base_pi.global_name) {
        uint32_t gid = pir_mod_find_global_by_name(ctx->mod, bp->base_pi.global_name,
                                                   bp->base_pi.obj_id, NULL);
        if (gid != PIR_INVALID_ID) {
            const PirGlobal *g = &ctx->mod->globals.data[gid];
            if (pir_is_pow2_u32(g->align)) {
                base_align = g->align;
            } else if (g->linkage != PIR_LINK_EXTERN && !g->is_weak_extern &&
                       g->has_type && ctx->target) {
                PirTypeLayout gly = pir_type_layout(ctx->mod, ctx->target, g->type);
                if (pir_is_pow2_u32(gly.align)) {
                    base_align = gly.align;
                }
            }
        }
    }
    if (base_align > 1u) {
        uint32_t eff = base_align;
        uint64_t uoff = (uint64_t)bp->total_off;
        while (eff > 1u && (uoff & (uint64_t)(eff - 1u)) != 0u) {
            eff >>= 1u;
        }
        if (bp->idx_v != PIR_INVALID_ID) {
            uint32_t ial = gvn_val_align_pow2(ctx, bp->idx_v, 0u);
            if (ial < eff) eff = ial;
        }
        if (eff > proven) proven = eff;
    }
    return proven;
}

static bool gvn_record_load_lanes(GvnCtx *ctx, PirInstId ld_iid, const PirInst *ld,
                                  uint32_t base_lane, bool is_bswapped, GvnLoadMergeState *st) {
    PirOperand ptr_op = ld->operands[0];
    if (ptr_op.kind == PIR_OPER_VAL) {
        ptr_op.u.val = resolve_alias(ctx, ptr_op.u.val);
    }
    GvnBytePtr bp;
    if (!gvn_decompose_byte_ptr(ctx, ptr_op, &bp)) return false;

    if (ld->ty.u.scalar == PIR_SCALAR_I8) {
        if (base_lane >= 4u || st->lanes[base_lane].present) return false;
        st->lanes[base_lane].ld_iid       = ld_iid;
        st->lanes[base_lane].ptr_op       = ptr_op;
        st->lanes[base_lane].ptr          = bp;
        st->lanes[base_lane].ld_align     = ld->align;
        st->lanes[base_lane].byte_in_load = 0u;
        st->lanes[base_lane].present      = true;
        st->lane_mask |= (uint8_t)(UINT32_C(1) << base_lane);
    } else if (ld->ty.u.scalar == PIR_SCALAR_I16) {
        if (base_lane + 1u >= 4u) return false;
        bool mem_is_be = (ctx->target->is_big_endian != is_bswapped);
        uint32_t l0 = mem_is_be ? (base_lane + 1u) : base_lane;
        uint32_t l1 = mem_is_be ? base_lane : (base_lane + 1u);
        if (st->lanes[l0].present || st->lanes[l1].present) return false;
        GvnBytePtr bp1 = bp;
        if (!gvn_safe_add_i64(bp.total_off, 1, &bp1.total_off)) return false;

        st->lanes[l0].ld_iid       = ld_iid;
        st->lanes[l0].ptr_op       = ptr_op;
        st->lanes[l0].ptr          = bp;
        st->lanes[l0].ld_align     = ld->align;
        st->lanes[l0].byte_in_load = 0u;
        st->lanes[l0].present      = true;

        st->lanes[l1].ld_iid       = ld_iid;
        st->lanes[l1].ptr_op       = ptr_op;
        st->lanes[l1].ptr          = bp1;
        st->lanes[l1].ld_align     = 1u;
        st->lanes[l1].byte_in_load = 1u;
        st->lanes[l1].present      = true;

        st->lane_mask |= (uint8_t)((UINT32_C(1) << l0) | (UINT32_C(1) << l1));
    } else {
        return false;
    }

    for (uint32_t k = 0u; k < st->nloads; ++k) {
        if (st->ld_iids[k] == ld_iid) return true;
    }
    if (st->nloads >= 4u) return false;
    st->ld_iids[st->nloads++] = ld_iid;
    return true;
}

static bool gvn_collect_byte_load_lanes(GvnCtx *ctx, PirBlockId blk_id,
                                        PirOperand op, uint32_t base_sh,
                                        uint32_t avail_bits, uint32_t depth,
                                        GvnLoadMergeState *st) {
    if (depth > 8u || base_sh >= 32u || (base_sh & 7u) != 0u || avail_bits < 8u) {
        return false;
    }
    if (op.kind != PIR_OPER_VAL) return false;
    PirValueId v = resolve_alias(ctx, op.u.val);
    if (v >= ctx->fn->values.len) return false;
    if (ctx->fn->values.data[v].def_block != blk_id) return false;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->results[0] != v || d->results[1] != PIR_INVALID_ID) return false;
    uint32_t dbits = pir_scalar_int_bits(d->ty);
    if (dbits == 0u || dbits > 64u) return false;

    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return gvn_collect_byte_load_lanes(ctx, blk_id, d->operands[0], base_sh,
                                           avail_bits, depth + 1u, st);
    }
    if ((d->op == PIR_OP_OR || d->op == PIR_OP_ADD) && d->operand_count == 2u) {
        if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
        uint32_t sub_avail = (dbits < avail_bits) ? dbits : avail_bits;
        return gvn_collect_byte_load_lanes(ctx, blk_id, d->operands[0], base_sh,
                                           sub_avail, depth + 1u, st) &&
               gvn_collect_byte_load_lanes(ctx, blk_id, d->operands[1], base_sh,
                                           sub_avail, depth + 1u, st);
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        if ((d->flags & PIR_FLAG_TRAP) != 0u) return false;
        uint64_t sh_c = 0u;
        if (!get_int_const(ctx, d->operands[1], dbits, &sh_c) || sh_c >= (uint64_t)dbits) {
            return false;
        }
        uint32_t sh = (uint32_t)sh_c;
        if ((sh & 7u) != 0u) return false;
        uint32_t eff_avail = (dbits < avail_bits) ? dbits : avail_bits;
        if (sh >= eff_avail || base_sh + sh >= 32u) return false;
        return gvn_collect_byte_load_lanes(ctx, blk_id, d->operands[0], base_sh + sh,
                                           eff_avail - sh, depth + 1u, st);
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits == 0u || sbits >= dbits) return false;
        uint32_t eff_avail = (sbits < avail_bits) ? sbits : avail_bits;
        return gvn_collect_byte_load_lanes(ctx, blk_id, d->operands[0], base_sh,
                                           eff_avail, depth + 1u, st);
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        PirOperand src_op;
        if (get_int_const(ctx, d->operands[1], dbits, &m)) {
            src_op = d->operands[0];
        } else if (get_int_const(ctx, d->operands[0], dbits, &m)) {
            src_op = d->operands[1];
        } else {
            return false;
        }
        uint32_t want_bits = (m == 0xFFu) ? 8u
                           : ((m == 0xFFFFu && avail_bits >= 16u) ? 16u : 0u);
        if (want_bits == 0u || src_op.kind != PIR_OPER_VAL) return false;
        PirValueId sv = resolve_alias(ctx, src_op.u.val);
        if (sv >= ctx->fn->values.len || ctx->fn->values.data[sv].def_block != blk_id) return false;
        PirInstId sdid = ctx->fn->values.data[sv].def_inst;
        if (sdid == PIR_INVALID_ID || sdid >= ctx->fn->insts.len) return false;
        const PirInst *sd = &ctx->fn->insts.data[sdid];
        if ((sd->op == PIR_OP_ZEXT || sd->op == PIR_OP_SEXT) && sd->operand_count == 1u &&
            pir_scalar_int_bits(sd->operands[0].type) == want_bits) {
            return gvn_collect_byte_load_lanes(ctx, blk_id, sd->operands[0], base_sh,
                                               want_bits, depth + 1u, st);
        }
        return false;
    }
    if (d->op == PIR_OP_BSWAP && d->operand_count == 1u &&
        d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I16 &&
        avail_bits >= 16u && d->operands[0].kind == PIR_OPER_VAL) {
        PirValueId lv = resolve_alias(ctx, d->operands[0].u.val);
        if (lv >= ctx->fn->values.len || ctx->fn->values.data[lv].def_block != blk_id) return false;
        PirInstId ldid = ctx->fn->values.data[lv].def_inst;
        if (ldid == PIR_INVALID_ID || ldid >= ctx->fn->insts.len) return false;
        const PirInst *ld = &ctx->fn->insts.data[ldid];
        if (ld->op != PIR_OP_LOAD || ld->flags != PIR_FLAG_NONE || ld->operand_count != 1u ||
            ld->results[0] != lv || ld->results[1] != PIR_INVALID_ID ||
            ld->ty.kind != PIR_TYPE_SCALAR || ld->ty.u.scalar != PIR_SCALAR_I16) {
            return false;
        }
        return gvn_record_load_lanes(ctx, ldid, ld, base_sh / 8u, true, st);
    }
    if (d->op == PIR_OP_LOAD && d->flags == PIR_FLAG_NONE && d->operand_count == 1u &&
        d->ty.kind == PIR_TYPE_SCALAR) {
        if (d->ty.u.scalar == PIR_SCALAR_I8 ||
            (d->ty.u.scalar == PIR_SCALAR_I16 && avail_bits >= 16u)) {
            return gvn_record_load_lanes(ctx, did, d, base_sh / 8u, false, st);
        }
    }
    return false;
}

/* Merge same-block OR/ADD trees assembling 2 contiguous bytes (u16) or 4 contiguous bytes (u32)
 * from non-volatile byte/halfword loads into a single wider load (+ optional bswap + zext). */
static void gvn_try_fold_byte_load_merge(GvnCtx *ctx, PirBlockId blk_id,
                                         uint32_t *j_io, PirInstId iid) {
    if (!ctx->aggressive || !ctx->target) return;
    PirInst *ins = &ctx->fn->insts.data[iid];
    if ((ins->op != PIR_OP_OR && ins->op != PIR_OP_ADD) ||
        ins->operand_count != 2u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return;
    }
    uint32_t res_bits = pir_scalar_int_bits(ins->ty);
    if (res_bits != 16u && res_bits != 32u && res_bits != 64u) return;

    GvnLoadMergeState st;
    memset(&st, 0, sizeof(st));
    if (!gvn_collect_byte_load_lanes(ctx, blk_id, ins->operands[0], 0u, res_bits, 0u, &st) ||
        !gvn_collect_byte_load_lanes(ctx, blk_id, ins->operands[1], 0u, res_bits, 0u, &st)) {
        return;
    }

    uint32_t width = 0u;
    if (st.lane_mask == 0x03u)      width = 2u;
    else if (st.lane_mask == 0x0Fu) width = 4u;
    else return;

    if (st.nloads < 2u) return;
    uint32_t max_ib = (ctx->target->caps.max_int_bits > 0u)
                      ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (width * 8u > max_ib || width * 8u > res_bits) return;

    const GvnBytePtr *p0 = &st.lanes[0].ptr;
    for (uint32_t k = 1u; k < width; ++k) {
        const GvnBytePtr *pk = &st.lanes[k].ptr;
        if (pk->addrspace != p0->addrspace ||
            pk->idx_v != p0->idx_v ||
            pk->idx_ext != p0->idx_ext) {
            return;
        }
        if (pir_alias_compare_bases(ctx->mod, &p0->base_pi, &pk->base_pi) != PIR_BASE_SAME) {
            return;
        }
    }

    bool is_le = true;
    bool is_be = true;
    int64_t off_le = st.lanes[0].ptr.total_off;
    int64_t off_be = st.lanes[width - 1u].ptr.total_off;
    if (off_le > INT64_MAX - (int64_t)width) is_le = false;
    if (off_be > INT64_MAX - (int64_t)width) is_be = false;
    for (uint32_t k = 0u; k < width; ++k) {
        if (is_le && st.lanes[k].ptr.total_off != off_le + (int64_t)k) {
            is_le = false;
        }
        if (is_be && st.lanes[width - 1u - k].ptr.total_off != off_be + (int64_t)k) {
            is_be = false;
        }
    }
    if (!is_le && !is_be) return;

    bool need_bswap = (is_be != ctx->target->is_big_endian);
    if (need_bswap && !ctx->target->caps.has_bitops) {
        return;
    }

    uint32_t lo_lane = is_be ? (width - 1u) : 0u;
    if (st.lanes[lo_lane].byte_in_load != 0u) return;

    uint32_t proven_align = gvn_byte_ptr_proven_align(ctx, &st.lanes[lo_lane].ptr,
                                                      st.lanes[lo_lane].ld_align);
    uint32_t emit_align = (proven_align >= 4u) ? 4u : proven_align;
    if (!ctx->target->caps.has_fast_unaligned && emit_align < width) {
        return;
    }

    /* Memory-ordering safety: verify all constituent loads lie in blk_id before *j_io
     * with no intervening store, call, fence, atomic, or volatile barrier. */
    const PirBlock *blk = &ctx->fn->blocks.data[blk_id];
    uint32_t cur_j = *j_io;
    uint32_t found_mask = 0u;
    uint32_t all_mask = (UINT32_C(1) << st.nloads) - 1u;
    uint32_t scan_limit = (cur_j > 256u) ? (cur_j - 256u) : 0u;
    for (uint32_t pos = cur_j; pos > scan_limit; --pos) {
        PirInstId mid_iid = blk->insts.data[pos - 1u];
        for (uint32_t k = 0u; k < st.nloads; ++k) {
            if (mid_iid == st.ld_iids[k]) {
                found_mask |= (UINT32_C(1) << k);
            }
        }
        if (found_mask == all_mask) break;
        const PirInst *mid = &ctx->fn->insts.data[mid_iid];
        uint32_t meff = pir_inst_effects(ctx->mod, ctx->fn, mid);
        if ((meff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
            return;
        }
    }
    if (found_mask != all_mask) return;

    PirOperand p_lo_op = st.lanes[lo_lane].ptr_op;
    pir_op_strip_call_meta(&p_lo_op);
    p_lo_op.has_explicit_type = false;
    if (p_lo_op.kind == PIR_OPER_VAL) {
        p_lo_op.u.val = resolve_alias(ctx, p_lo_op.u.val);
        p_lo_op.type  = ctx->fn->values.data[p_lo_op.u.val].type;
    } else if (p_lo_op.kind == PIR_OPER_SYM) {
        p_lo_op.type = pir_type_ptr_as(st.lanes[lo_lane].ptr.addrspace);
    } else {
        return;
    }

    PirType load_ty = pir_type_scalar(width == 2u ? PIR_SCALAR_I16 : PIR_SCALAR_I32);
    PirType res_ty  = ins->ty;
    uint32_t sline  = ins->src_line;
    uint32_t sloc   = ins->loc_idx;

    if (!need_bswap && res_bits == width * 8u) {
        ins->op            = PIR_OP_LOAD;
        ins->ty            = load_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->align         = emit_align;
        ins->imm_u64       = 0u;
        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
        ins->operands[0]   = p_lo_op;
        ins->operand_count = 1u;
        if (ctx->use_counts && p_lo_op.kind == PIR_OPER_VAL && p_lo_op.u.val < ctx->nvals) {
            ctx->use_counts[p_lo_op.u.val]++;
        }
        ctx->changed = true;
        return;
    }

    PirValueId v_ld = pir_fn_new_val(ctx->mod, ctx->fn, "ldm", load_ty, blk_id, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst i_ld = pir_make_inst(PIR_OP_LOAD, load_ty, sline, sloc);
    i_ld.flags         = PIR_FLAG_NONE;
    i_ld.align         = emit_align;
    i_ld.operand_count = 1u;
    i_ld.operands      = pir_alloc_ops(ctx->mod, 1u);
    i_ld.operands[0]   = p_lo_op;
    i_ld.results[0]    = v_ld;
    gvn_insert_inst_before(ctx, blk_id, j_io, i_ld);

    PirValueId v_cur = v_ld;
    if (need_bswap && res_bits == width * 8u) {
        ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_BSWAP;
        ins->ty            = load_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->align         = 0u;
        ins->imm_u64       = 0u;
        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
        ins->operands[0]   = pir_op_val(v_ld, load_ty);
        ins->operand_count = 1u;
        if (ctx->use_counts && v_ld < ctx->nvals) ctx->use_counts[v_ld]++;
        ctx->changed = true;
        return;
    }

    if (need_bswap) {
        v_cur = gvn_emit_un_before(ctx, blk_id, j_io, PIR_OP_BSWAP, load_ty,
                                   pir_op_val(v_ld, load_ty), sline, sloc, "ldbs");
    }
    ins = &ctx->fn->insts.data[iid];
    ins->op            = PIR_OP_ZEXT;
    ins->ty            = res_ty;
    ins->flags         = PIR_FLAG_NONE;
    ins->align         = 0u;
    ins->imm_u64       = 0u;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = pir_op_val(v_cur, load_ty);
    ins->operand_count = 1u;
    if (ctx->use_counts && v_cur < ctx->nvals) ctx->use_counts[v_cur]++;
    ctx->changed = true;
}

/* Optimistic sound range-join fixed-point over block parameters.
 * Propagates self-bounded ranges (e.g. modular accumulators, ring-buffer indices,
 * bit-masked flags) across nested loops and conditional merge PHIs before the GVN walk. */
static void gvn_seed_self_bounded_phi_ranges(GvnCtx *ctx) {
    if (!ctx->aggressive || !ctx->ranges || ctx->nvals == 0u || ctx->fn->blocks.len <= 1u) {
        return;
    }
    uint32_t nv = ctx->nvals;
    uint32_t nb = ctx->fn->blocks.len;
    bool any_phi = false;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (ctx->fn->blocks.data[b].params.len > 0u) { any_phi = true; break; }
    }
    if (!any_phi) return;

    uint8_t *st    = (uint8_t *)calloc(nv, sizeof(uint8_t)); /* 0=UNSET, 1=BOUNDED, 2=BOTTOM */
    int64_t *plo   = (int64_t *)calloc(nv, sizeof(int64_t));
    int64_t *phi   = (int64_t *)calloc(nv, sizeof(int64_t));
    uint8_t *is_bp = (uint8_t *)calloc(nv, sizeof(uint8_t));
    if (!st || !plo || !phi || !is_bp) abort();

    for (uint32_t b = 1u; b < nb; ++b) {
        const PirBlock *blk = &ctx->fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId p = blk->params.data[k];
            if (p < nv && pir_scalar_int_bits(ctx->fn->values.data[p].type) > 0u) {
                is_bp[p] = 1u;
            }
        }
    }

    bool changed = true;
    for (uint32_t iter = 0u; changed && iter < 16u; ++iter) {
        changed = false;
        for (uint32_t b = 1u; b < nb; ++b) {
            const PirBlock *blk = &ctx->fn->blocks.data[b];
            uint32_t np = blk->params.len;
            if (np == 0u || ctx->cfg->preds[b].len == 0u) continue;
            for (uint32_t k = 0u; k < np; ++k) {
                PirValueId p = blk->params.data[k];
                if (p >= nv || !is_bp[p] || st[p] == 2u) continue;
                uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
                uint8_t nst = st[p];
                int64_t nlo = plo[p], nhi = phi[p];
                for (uint32_t pi = 0u; pi < ctx->cfg->preds[b].len && nst != 2u; ++pi) {
                    PirBlockId pred = ctx->cfg->preds[b].data[pi];
                    if (pred >= nb) { nst = 2u; break; }
                    const PirBlock *pb = &ctx->fn->blocks.data[pred];
                    if (pb->insts.len == 0u) { nst = 2u; break; }
                    const PirInst *pt = &ctx->fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(pt);
                    for (uint32_t ti = 0u; ti < nt && nst != 2u; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
                        if (bt->target != b) continue;
                        if (k >= bt->arg_count) { nst = 2u; break; }
                        PirOperand op = bt->args[k];
                        int64_t alo = 0, ahi = 0;
                        if (gvn_static_val_range(ctx, op, bits, &alo, &ahi, 0)) {
                            if (nst == 0u) { nst = 1u; nlo = alo; nhi = ahi; }
                            else { if (alo < nlo) nlo = alo; if (ahi > nhi) nhi = ahi; }
                        } else if (op.kind == PIR_OPER_VAL) {
                            PirValueId av = resolve_alias(ctx, op.u.val);
                            if (av == p) continue;
                            if (av < nv && is_bp[av] &&
                                pir_scalar_int_bits(ctx->fn->values.data[av].type) == bits) {
                                if (st[av] == 2u) {
                                    nst = 2u;
                                } else if (st[av] == 1u) {
                                    if (nst == 0u) { nst = 1u; nlo = plo[av]; nhi = phi[av]; }
                                    else {
                                        if (plo[av] < nlo) nlo = plo[av];
                                        if (phi[av] > nhi) nhi = phi[av];
                                    }
                                }
                            } else {
                                nst = 2u;
                            }
                        } else {
                            nst = 2u;
                        }
                    }
                }
                if (nst == 1u && nlo <= smin && nhi >= smax) nst = 2u;
                if (nst != st[p] || (nst == 1u && (nlo != plo[p] || nhi != phi[p]))) {
                    st[p] = nst;
                    plo[p] = nlo;
                    phi[p] = nhi;
                    changed = true;
                }
            }
        }
    }

    if (!changed) {
        for (uint32_t b = 1u; b < nb; ++b) {
            const PirBlock *blk = &ctx->fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                PirValueId p = blk->params.data[k];
                if (p >= nv || st[p] != 1u) continue;
                uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                bool ok = true;
                for (uint32_t pi = 0u; pi < ctx->cfg->preds[b].len && ok; ++pi) {
                    const PirBlock *pb = &ctx->fn->blocks.data[ctx->cfg->preds[b].data[pi]];
                    const PirInst *pt = &ctx->fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(pt);
                    for (uint32_t ti = 0u; ti < nt && ok; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
                        if (bt->target != b) continue;
                        PirOperand op = bt->args[k];
                        int64_t alo = 0, ahi = 0;
                        if (gvn_static_val_range(ctx, op, bits, &alo, &ahi, 0)) continue;
                        if (op.kind == PIR_OPER_VAL) {
                            PirValueId av = resolve_alias(ctx, op.u.val);
                            if (av < nv && st[av] == 1u) continue;
                        }
                        ok = false;
                    }
                }
                if (ok) {
                    gvn_narrow_range(ctx, p, bits, plo[p], phi[p]);
                }
            }
        }
    }
    free(st);
    free(plo);
    free(phi);
    free(is_bp);
}

/* =========================================================================
 * Sound Multi-Block / Nested-Loop Block-Parameter Interval Fixed-Point
 * (Abstract Interpretation with Per-Bound Widening & CMP_EQ/CMP_NE Tightening)
 * ========================================================================= */

typedef struct {
    GvnCtx          *ctx;
    uint32_t         nv;
    uint32_t         nb;
    uint8_t         *is_bp;
    uint8_t         *phi_st;
    int64_t         *phi_lo;
    int64_t         *phi_hi;
    uint8_t         *lo_chg;
    uint8_t         *hi_chg;
    uint8_t         *next_st;
    int64_t         *next_lo;
    int64_t         *next_hi;
    bool            *blk_reach;
    bool             reach_changed;
    GvnRange        *vr;
    GvnRangeUndoVec  undo;
} GvnPhiFp;

static bool fp_get_range(const GvnPhiFp *fp, PirOperand op, uint32_t bits,
                         int64_t *lo_out, int64_t *hi_out) {
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    *lo_out = smin;
    *hi_out = smax;
    if (op.kind == PIR_OPER_IMM_INT) {
        uint64_t raw = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
        int64_t sv = pir_sext_bits(raw & pir_mask_bits(bits), bits);
        *lo_out = sv;
        *hi_out = sv;
        return true;
    }
    if (op.kind == PIR_OPER_VAL) {
        PirValueId v = resolve_alias(fp->ctx, op.u.val);
        if (v < fp->nv) {
            bool has = false;
            int64_t lo = smin, hi = smax;
            if (fp->vr[v].valid && fp->vr[v].bits == (uint8_t)bits) {
                lo = fp->vr[v].slo;
                hi = fp->vr[v].shi;
                has = true;
            }
            if (fp->ctx->ranges && fp->ctx->ranges[v].valid &&
                fp->ctx->ranges[v].bits == (uint8_t)bits) {
                if (fp->ctx->ranges[v].slo > lo) lo = fp->ctx->ranges[v].slo;
                if (fp->ctx->ranges[v].shi < hi) hi = fp->ctx->ranges[v].shi;
                has = true;
            }
            if (has && lo <= hi) {
                *lo_out = lo;
                *hi_out = hi;
                return true;
            }
        }
    }
    return false;
}

static void fp_undo_to(GvnPhiFp *fp, uint32_t saved) {
    while (fp->undo.len > saved) {
        fp->undo.len--;
        GvnRangeUndo u = fp->undo.data[fp->undo.len];
        fp->vr[u.val] = u.prev;
    }
}

/* Narrow fp->vr[v] to intersection with [lo, hi]; returns false on contradiction (lo > hi). */
static bool fp_narrow(GvnPhiFp *fp, PirValueId v, uint32_t bits, int64_t lo, int64_t hi) {
    if (v >= fp->nv || bits == 0u || bits > 64u) return true;
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    if (lo < smin) lo = smin;
    if (hi > smax) hi = smax;
    if (lo > hi) return false;

    int64_t clo = smin, chi = smax;
    bool had_cur = fp->vr[v].valid && fp->vr[v].bits == (uint8_t)bits;
    if (had_cur) {
        clo = fp->vr[v].slo;
        chi = fp->vr[v].shi;
    }
    if (fp->ctx->ranges && fp->ctx->ranges[v].valid &&
        fp->ctx->ranges[v].bits == (uint8_t)bits) {
        if (fp->ctx->ranges[v].slo > clo) clo = fp->ctx->ranges[v].slo;
        if (fp->ctx->ranges[v].shi < chi) chi = fp->ctx->ranges[v].shi;
    }
    if (clo > lo) lo = clo;
    if (chi < hi) hi = chi;
    if (lo > hi) return false;
    if (had_cur && lo == fp->vr[v].slo && hi == fp->vr[v].shi) return true;
    if (!had_cur && lo == smin && hi == smax) return true;

    GvnRangeUndo u = { v, fp->vr[v] };
    PIR_VEC_PUSH(&fp->undo, u);
    fp->vr[v].slo   = lo;
    fp->vr[v].shi   = hi;
    fp->vr[v].bits  = (uint8_t)bits;
    fp->vr[v].valid = true;

    /* Back-propagate through injective SEXT / ZEXT. */
    PirInstId did = fp->ctx->fn->values.data[v].def_inst;
    if (did != PIR_INVALID_ID) {
        const PirInst *d = &fp->ctx->fn->insts.data[did];
        if (d->op == PIR_OP_SEXT && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL) {
            PirValueId src = resolve_alias(fp->ctx, d->operands[0].u.val);
            uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
            if (sbits > 0u && sbits < bits && src < fp->nv) {
                if (lo > gvn_smax(sbits) || hi < gvn_smin(sbits)) return false;
                if (!fp_narrow(fp, src, sbits, lo, hi)) return false;
            }
        } else if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
                   d->operands[0].kind == PIR_OPER_VAL) {
            PirValueId src = resolve_alias(fp->ctx, d->operands[0].u.val);
            uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
            if (sbits > 0u && sbits < bits && sbits <= 62u && src < fp->nv) {
                int64_t zumax = (int64_t)((UINT64_C(1) << sbits) - 1u);
                if (hi < 0 || lo > zumax) return false;
                if (lo >= 0 && hi <= gvn_smax(sbits)) {
                    if (!fp_narrow(fp, src, sbits, lo, hi)) return false;
                }
            }
        }
    }
    return true;
}

/* Evaluate integer comparison on signed intervals [alo, ahi] and [blo, bhi].
 * Returns 1 if always true, 0 if always false, -1 if indeterminate. */
static int fp_eval_cmp_range(PirOpcode op, uint32_t bits,
                             int64_t alo, int64_t ahi, int64_t blo, int64_t bhi) {
    uint64_t mask = pir_mask_bits(bits);
    if (op == PIR_OP_CMP_EQ) {
        if (alo == ahi && blo == bhi && alo == blo) return 1;
        if (ahi < blo || bhi < alo) return 0;
        return -1;
    }
    if (op == PIR_OP_CMP_NE) {
        if (ahi < blo || bhi < alo) return 1;
        if (alo == ahi && blo == bhi && alo == blo) return 0;
        return -1;
    }
    if (op == PIR_OP_CMP_LT_S) {
        if (ahi < blo) return 1;
        if (alo >= bhi) return 0;
        return -1;
    }
    if (op == PIR_OP_CMP_LE_S) {
        if (ahi <= blo) return 1;
        if (alo > bhi) return 0;
        return -1;
    }
    if (op == PIR_OP_CMP_GT_S) {
        if (alo > bhi) return 1;
        if (ahi <= blo) return 0;
        return -1;
    }
    if (op == PIR_OP_CMP_GE_S) {
        if (alo >= bhi) return 1;
        if (ahi < blo) return 0;
        return -1;
    }
    /* Unsigned compares: when both intervals have consistent sign (do not straddle 0),
     * unsigned order preserves signed order within [0, smax] or [smin, -1]. */
    bool a_same_sign = (alo >= 0) || (ahi < 0);
    bool b_same_sign = (blo >= 0) || (bhi < 0);
    if (a_same_sign && b_same_sign) {
        uint64_t ualo = (uint64_t)alo & mask;
        uint64_t uahi = (uint64_t)ahi & mask;
        uint64_t ublo = (uint64_t)blo & mask;
        uint64_t ubhi = (uint64_t)bhi & mask;
        if (op == PIR_OP_CMP_LT_U) {
            if (uahi < ublo) return 1;
            if (ualo >= ubhi) return 0;
        } else if (op == PIR_OP_CMP_LE_U) {
            if (uahi <= ublo) return 1;
            if (ualo > ubhi) return 0;
        } else if (op == PIR_OP_CMP_GT_U) {
            if (ualo > ubhi) return 1;
            if (uahi <= ublo) return 0;
        } else if (op == PIR_OP_CMP_GE_U) {
            if (ualo >= ubhi) return 1;
            if (uahi < ublo) return 0;
        }
    }
    return -1;
}

static bool fp_apply_cond(GvnPhiFp *fp, PirOperand cond_op, bool is_true, int depth);

/* Evaluate `op` in the current (possibly guard-refined) fp->vr environment.
 * Re-evaluates shallow pure ops (ADD/SUB/SELECT/casts) so guards on their inputs
 * immediately refine shifted/selected arms (e.g. select(x != MAX, x + 1, -1)). */
static void fp_eval_op(GvnPhiFp *fp, PirOperand op, uint32_t bits, int depth,
                       int64_t *lo_out, int64_t *hi_out) {
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    int64_t lo = smin, hi = smax;
    (void)fp_get_range(fp, op, bits, &lo, &hi);
    if (depth >= 2 || op.kind != PIR_OPER_VAL) {
        *lo_out = lo;
        *hi_out = hi;
        return;
    }
    PirValueId v = resolve_alias(fp->ctx, op.u.val);
    if (v >= fp->nv) {
        *lo_out = lo;
        *hi_out = hi;
        return;
    }
    PirInstId did = fp->ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) {
        *lo_out = lo;
        *hi_out = hi;
        return;
    }
    const PirInst *d = &fp->ctx->fn->insts.data[did];
    int64_t rlo = smin, rhi = smax;
    bool got = false;
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        fp_eval_op(fp, d->operands[0], bits, depth + 1, &rlo, &rhi);
        got = true;
    } else if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB ||
                (d->op == PIR_OP_ADD_OVF_S && d->results[0] == v) ||
                (d->op == PIR_OP_SUB_OVF_S && d->results[0] == v)) &&
               d->operand_count == 2u && pir_scalar_int_bits(d->ty) == bits) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        fp_eval_op(fp, d->operands[0], bits, depth + 1, &alo, &ahi);
        fp_eval_op(fp, d->operands[1], bits, depth + 1, &blo, &bhi);
        bool is_add = (d->op == PIR_OP_ADD || d->op == PIR_OP_ADD_OVF_S);
        int64_t tlo = 0, thi = 0;
        bool ok = is_add
            ? (gvn_safe_add_i64(alo, blo, &tlo) && gvn_safe_add_i64(ahi, bhi, &thi))
            : (gvn_safe_sub_i64(alo, bhi, &tlo) && gvn_safe_sub_i64(ahi, blo, &thi));
        if (ok && tlo >= smin && thi <= smax) {
            rlo = tlo;
            rhi = thi;
            got = true;
        }
    } else if (d->op == PIR_OP_SEXT && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits > 0u && sbits < bits) {
            fp_eval_op(fp, d->operands[0], sbits, depth + 1, &rlo, &rhi);
            got = true;
        }
    } else if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits > 0u && sbits < bits) {
            int64_t slo = 0, shi = 0;
            fp_eval_op(fp, d->operands[0], sbits, depth + 1, &slo, &shi);
            if (slo >= 0) {
                rlo = slo; rhi = shi; got = true;
            } else if (sbits <= 62u) {
                rlo = 0; rhi = (int64_t)((UINT64_C(1) << sbits) - 1u); got = true;
            }
        }
    } else if (d->op == PIR_OP_TRUNC && d->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        if (sbits > bits && sbits <= 64u) {
            int64_t slo = 0, shi = 0;
            fp_eval_op(fp, d->operands[0], sbits, depth + 1, &slo, &shi);
            if (slo >= smin && shi <= smax) {
                rlo = slo; rhi = shi; got = true;
            }
        }
    } else if (d->op == PIR_OP_SELECT && d->operand_count == 3u &&
               pir_scalar_int_bits(d->ty) == bits) {
        int64_t u_lo = smax, u_hi = smin;
        bool any = false;
        uint32_t saved = fp->undo.len;
        if (fp_apply_cond(fp, d->operands[0], true, 0)) {
            int64_t tlo = 0, thi = 0;
            fp_eval_op(fp, d->operands[1], bits, depth + 1, &tlo, &thi);
            u_lo = tlo; u_hi = thi; any = true;
        }
        fp_undo_to(fp, saved);
        if (fp_apply_cond(fp, d->operands[0], false, 0)) {
            int64_t flo = 0, fhi = 0;
            fp_eval_op(fp, d->operands[2], bits, depth + 1, &flo, &fhi);
            if (!any) { u_lo = flo; u_hi = fhi; any = true; }
            else {
                if (flo < u_lo) u_lo = flo;
                if (fhi > u_hi) u_hi = fhi;
            }
        }
        fp_undo_to(fp, saved);
        if (any && u_lo <= u_hi) {
            rlo = u_lo; rhi = u_hi; got = true;
        }
    }
    if (got && rlo <= rhi) {
        if (rlo > lo) lo = rlo;
        if (rhi < hi) hi = rhi;
        if (lo > hi) {
            lo = rlo;
            hi = rhi;
        }
    }
    *lo_out = lo;
    *hi_out = hi;
}

/* Apply condition fact `(cond_op == is_true)` to fp->vr. Returns false if provably impossible. */
static bool fp_apply_cond(GvnPhiFp *fp, PirOperand cond_op, bool is_true, int depth) {
    if (depth > 4) return true;
    uint32_t vbits = pir_scalar_int_bits(cond_op.type);
    if (vbits > 0u && vbits <= 64u) {
        int64_t clo = 0, chi = 0;
        if (fp_get_range(fp, cond_op, vbits, &clo, &chi)) {
            if (is_true && clo == 0 && chi == 0) return false;
            if (!is_true && (clo > 0 || chi < 0)) return false;
        }
    }
    if (cond_op.kind != PIR_OPER_VAL) return true;
    PirValueId v = resolve_alias(fp->ctx, cond_op.u.val);
    if (v >= fp->nv) return true;
    if (vbits > 0u && vbits <= 64u) {
        if (!is_true) {
            if (!fp_narrow(fp, v, vbits, 0, 0)) return false;
        } else {
            int64_t clo = 0, chi = 0;
            if (fp_get_range(fp, cond_op, vbits, &clo, &chi) && clo >= 0 && chi <= 1) {
                if (!fp_narrow(fp, v, vbits, 1, 1)) return false;
            }
        }
    }
    PirInstId did = fp->ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return true;
    const PirInst *d = &fp->ctx->fn->insts.data[did];
    if (d->op == PIR_OP_OR && !is_true && d->operand_count == 2u) {
        return fp_apply_cond(fp, d->operands[0], false, depth + 1) &&
               fp_apply_cond(fp, d->operands[1], false, depth + 1);
    }
    if (d->op == PIR_OP_AND && is_true && d->operand_count == 2u) {
        return fp_apply_cond(fp, d->operands[0], true, depth + 1) &&
               fp_apply_cond(fp, d->operands[1], true, depth + 1);
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_COPY) &&
        d->operand_count == 1u) {
        return fp_apply_cond(fp, d->operands[0], is_true, depth + 1);
    }
    if (d->op == PIR_OP_XOR && d->operand_count == 2u && vbits > 0u && vbits <= 64u) {
        int64_t c0lo = 0, c0hi = 0, c1lo = 0, c1hi = 0;
        PirOperand other;
        bool ok = false;
        if (fp_get_range(fp, d->operands[1], vbits, &c1lo, &c1hi) && c1lo == 1 && c1hi == 1) {
            other = d->operands[0]; ok = true;
        } else if (fp_get_range(fp, d->operands[0], vbits, &c0lo, &c0hi) && c0lo == 1 && c0hi == 1) {
            other = d->operands[1]; ok = true;
        }
        if (ok && other.kind == PIR_OPER_VAL) {
            int64_t olo = 0, ohi = 0;
            if (fp_get_range(fp, other, vbits, &olo, &ohi) && olo >= 0 && ohi <= 1) {
                return fp_apply_cond(fp, other, !is_true, depth + 1);
            }
        }
        return true;
    }
    if (d->operand_count != 2u) return true;

    /* Overflow-flag == 0 facts from checked signed arithmetic. */
    if (!is_true && d->results[1] == v && d->results[0] != PIR_INVALID_ID &&
        (d->op == PIR_OP_ADD_OVF_S || d->op == PIR_OP_SUB_OVF_S)) {
        uint32_t dbits = pir_scalar_int_bits(d->ty);
        if (dbits > 0u && dbits <= 64u) {
            int64_t dsmin = gvn_smin(dbits), dsmax = gvn_smax(dbits);
            int64_t klo = 0, khi = 0;
            if (d->op == PIR_OP_ADD_OVF_S) {
                PirValueId xv = PIR_INVALID_ID;
                if (d->operands[0].kind == PIR_OPER_VAL &&
                    fp_get_range(fp, d->operands[1], dbits, &klo, &khi) && klo == khi) {
                    xv = resolve_alias(fp->ctx, d->operands[0].u.val);
                } else if (d->operands[1].kind == PIR_OPER_VAL &&
                           fp_get_range(fp, d->operands[0], dbits, &klo, &khi) && klo == khi) {
                    xv = resolve_alias(fp->ctx, d->operands[1].u.val);
                }
                if (xv != PIR_INVALID_ID && xv < fp->nv) {
                    if (klo > 0) {
                        if (!fp_narrow(fp, xv, dbits, dsmin, dsmax - klo)) return false;
                        if (!fp_narrow(fp, d->results[0], dbits, dsmin + klo, dsmax)) return false;
                    } else if (klo < 0 && klo > dsmin) {
                        if (!fp_narrow(fp, xv, dbits, dsmin - klo, dsmax)) return false;
                        if (!fp_narrow(fp, d->results[0], dbits, dsmin, dsmax + klo)) return false;
                    }
                }
            } else if (d->operands[0].kind == PIR_OPER_VAL &&
                       fp_get_range(fp, d->operands[1], dbits, &klo, &khi) && klo == khi) {
                PirValueId xv = resolve_alias(fp->ctx, d->operands[0].u.val);
                if (xv < fp->nv) {
                    if (klo > 0) {
                        if (!fp_narrow(fp, xv, dbits, dsmin + klo, dsmax)) return false;
                        if (!fp_narrow(fp, d->results[0], dbits, dsmin, dsmax - klo)) return false;
                    } else if (klo < 0 && klo > dsmin) {
                        if (!fp_narrow(fp, xv, dbits, dsmin, dsmax + klo)) return false;
                        if (!fp_narrow(fp, d->results[0], dbits, dsmin - klo, dsmax)) return false;
                    }
                }
            }
        }
        return true;
    }

    uint32_t cbits = pir_scalar_int_bits(d->ty);
    if (cbits == 0u || cbits > 64u) return true;
    PirOpcode op = d->op;
    if (op < PIR_OP_CMP_EQ || op > PIR_OP_CMP_GE_U) return true;
    if (!is_true && !pir_cmp_invert(op, &op)) return true;

    int64_t smin = gvn_smin(cbits), smax = gvn_smax(cbits);
    int64_t alo = smin, ahi = smax, blo = smin, bhi = smax;
    fp_get_range(fp, d->operands[0], cbits, &alo, &ahi);
    fp_get_range(fp, d->operands[1], cbits, &blo, &bhi);

    int ev = fp_eval_cmp_range(op, cbits, alo, ahi, blo, bhi);
    if (ev == 0) return false; /* Contradiction: edge is infeasible! */

    if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
        op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U) {
        PirOperand u_lo_op = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U) ? d->operands[0] : d->operands[1];
        PirOperand u_hi_op = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U) ? d->operands[1] : d->operands[0];
        bool is_strict = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GT_U);
        int64_t hlo = smin, hhi = smax;
        bool got_h = fp_get_range(fp, u_hi_op, cbits, &hlo, &hhi);
        if (u_lo_op.kind == PIR_OPER_VAL && got_h && hlo == hhi) {
            uint64_t c = (uint64_t)hlo & pir_mask_bits(cbits);
            if (is_strict && c == 0u) return false;
            uint64_t umax = is_strict ? (c - 1u) : c;
            PirValueId lv = resolve_alias(fp->ctx, u_lo_op.u.val);
            if (umax <= (uint64_t)smax) {
                if (!fp_narrow(fp, lv, cbits, 0, (int64_t)umax)) return false;
            }
            /* Unwrap shifted unsigned range check: (x - lo) <=_u span -> x in [lo, lo + span]. */
            if (umax <= (uint64_t)INT64_MAX && lv < fp->nv) {
                PirInstId ldid = fp->ctx->fn->values.data[lv].def_inst;
                if (ldid != PIR_INVALID_ID) {
                    const PirInst *ld = &fp->ctx->fn->insts.data[ldid];
                    if ((ld->op == PIR_OP_SUB || ld->op == PIR_OP_ADD) &&
                        ld->operand_count == 2u && pir_scalar_int_bits(ld->ty) == cbits) {
                        int64_t klo = 0, khi = 0;
                        uint64_t lo_raw = 0u;
                        PirValueId xv = PIR_INVALID_ID;
                        uint64_t cmask = pir_mask_bits(cbits);
                        if (ld->op == PIR_OP_SUB && ld->operands[0].kind == PIR_OPER_VAL &&
                            fp_get_range(fp, ld->operands[1], cbits, &klo, &khi) && klo == khi) {
                            xv = resolve_alias(fp->ctx, ld->operands[0].u.val);
                            lo_raw = (uint64_t)klo & cmask;
                        } else if (ld->op == PIR_OP_ADD && ld->operands[0].kind == PIR_OPER_VAL &&
                                   fp_get_range(fp, ld->operands[1], cbits, &klo, &khi) && klo == khi) {
                            xv = resolve_alias(fp->ctx, ld->operands[0].u.val);
                            lo_raw = (UINT64_C(0) - (uint64_t)klo) & cmask;
                        } else if (ld->op == PIR_OP_ADD && ld->operands[1].kind == PIR_OPER_VAL &&
                                   fp_get_range(fp, ld->operands[0], cbits, &klo, &khi) && klo == khi) {
                            xv = resolve_alias(fp->ctx, ld->operands[1].u.val);
                            lo_raw = (UINT64_C(0) - (uint64_t)klo) & cmask;
                        }
                        if (xv != PIR_INVALID_ID && xv < fp->nv) {
                            int64_t slo = pir_sext_bits(lo_raw, cbits);
                            int64_t shi = 0;
                            if (gvn_safe_add_i64(slo, (int64_t)umax, &shi) && shi <= smax) {
                                if (!fp_narrow(fp, xv, cbits, slo, shi)) return false;
                            }
                        }
                    }
                }
            }
        } else if (u_lo_op.kind == PIR_OPER_VAL && got_h && hlo >= 0) {
            if (!is_strict) {
                if (!fp_narrow(fp, resolve_alias(fp->ctx, u_lo_op.u.val), cbits, 0, hhi)) return false;
            } else if (hhi > 0) {
                if (!fp_narrow(fp, resolve_alias(fp->ctx, u_lo_op.u.val), cbits, 0, hhi - 1)) return false;
            } else {
                return false;
            }
        }
        return true;
    }

    if (d->operands[0].kind == PIR_OPER_VAL) {
        PirValueId xv = resolve_alias(fp->ctx, d->operands[0].u.val);
        if (op == PIR_OP_CMP_EQ) {
            if (!fp_narrow(fp, xv, cbits, blo, bhi)) return false;
        } else if (op == PIR_OP_CMP_LT_S) {
            if (bhi == smin) return false;
            if (!fp_narrow(fp, xv, cbits, smin, bhi - 1)) return false;
        } else if (op == PIR_OP_CMP_LE_S) {
            if (!fp_narrow(fp, xv, cbits, smin, bhi)) return false;
        } else if (op == PIR_OP_CMP_GT_S) {
            if (blo == smax) return false;
            if (!fp_narrow(fp, xv, cbits, blo + 1, smax)) return false;
        } else if (op == PIR_OP_CMP_GE_S) {
            if (!fp_narrow(fp, xv, cbits, blo, smax)) return false;
        } else if (op == PIR_OP_CMP_NE && blo == bhi) {
            if (blo == alo && blo == ahi) return false;
            if (blo == alo && alo < ahi) {
                if (!fp_narrow(fp, xv, cbits, alo + 1, ahi)) return false;
            } else if (blo == ahi && ahi > alo) {
                if (!fp_narrow(fp, xv, cbits, alo, ahi - 1)) return false;
            }
        }
    }
    if (d->operands[1].kind == PIR_OPER_VAL) {
        PirValueId yv = resolve_alias(fp->ctx, d->operands[1].u.val);
        if (op == PIR_OP_CMP_EQ) {
            if (!fp_narrow(fp, yv, cbits, alo, ahi)) return false;
        } else if (op == PIR_OP_CMP_GT_S) {
            if (ahi == smin) return false;
            if (!fp_narrow(fp, yv, cbits, smin, ahi - 1)) return false;
        } else if (op == PIR_OP_CMP_GE_S) {
            if (!fp_narrow(fp, yv, cbits, smin, ahi)) return false;
        } else if (op == PIR_OP_CMP_LT_S) {
            if (alo == smax) return false;
            if (!fp_narrow(fp, yv, cbits, alo + 1, smax)) return false;
        } else if (op == PIR_OP_CMP_LE_S) {
            if (!fp_narrow(fp, yv, cbits, alo, smax)) return false;
        } else if (op == PIR_OP_CMP_NE && alo == ahi) {
            if (alo == blo && alo == bhi) return false;
            if (alo == blo && blo < bhi) {
                if (!fp_narrow(fp, yv, cbits, blo + 1, bhi)) return false;
            } else if (alo == bhi && bhi > blo) {
                if (!fp_narrow(fp, yv, cbits, blo, bhi - 1)) return false;
            }
        }
    }
    return true;
}

static void fp_set_def_range(GvnPhiFp *fp, PirValueId v, uint32_t bits, int64_t lo, int64_t hi) {
    if (v == PIR_INVALID_ID || v >= fp->nv || bits == 0u || bits > 64u || lo > hi) return;
    int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
    if (lo < smin) lo = smin;
    if (hi > smax) hi = smax;
    if (lo > hi) return;
    fp->vr[v].slo   = lo;
    fp->vr[v].shi   = hi;
    fp->vr[v].bits  = (uint8_t)bits;
    fp->vr[v].valid = true;
}

static void fp_eval_inst(GvnPhiFp *fp, const PirInst *ins) {
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || res >= fp->nv) return;

    if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U && ins->operand_count == 2u) {
        uint32_t cbits = pir_scalar_int_bits(ins->ty);
        if (cbits > 0u && cbits <= 64u) {
            int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
            fp_get_range(fp, ins->operands[0], cbits, &alo, &ahi);
            fp_get_range(fp, ins->operands[1], cbits, &blo, &bhi);
            int ev = fp_eval_cmp_range(ins->op, cbits, alo, ahi, blo, bhi);
            if (ev == 0) fp_set_def_range(fp, res, 8u, 0, 0);
            else if (ev == 1) fp_set_def_range(fp, res, 8u, 1, 1);
            else fp_set_def_range(fp, res, 8u, 0, 1);
        } else {
            fp_set_def_range(fp, res, 8u, 0, 1);
        }
        return;
    }

    uint32_t dbits = pir_scalar_int_bits(ins->ty);
    if (dbits == 0u || dbits > 64u) return;
    int64_t smin = gvn_smin(dbits), smax = gvn_smax(dbits);

    if (ins->op == PIR_OP_CONST && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_IMM_INT) {
        uint64_t raw = ins->operands[0].u.imm_int.is_negative
                       ? (UINT64_C(0) - ins->operands[0].u.imm_int.lo)
                       : ins->operands[0].u.imm_int.lo;
        int64_t sv = pir_sext_bits(raw & pir_mask_bits(dbits), dbits);
        fp_set_def_range(fp, res, dbits, sv, sv);
    } else if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
        int64_t alo = 0, ahi = 0;
        if (fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi)) {
            fp_set_def_range(fp, res, dbits, alo, ahi);
        }
    } else if (ins->op == PIR_OP_LOAD && ins->operand_count == 1u &&
               fp->ctx->alloca_val_map && fp->ctx->alloca_ranges &&
               ins->operands[0].kind == PIR_OPER_VAL) {
        PirValueId pv = resolve_alias(fp->ctx, ins->operands[0].u.val);
        if (pv < fp->ctx->init_nvals) {
            int32_t ci = fp->ctx->alloca_val_map[pv];
            if (ci >= 0 && (uint32_t)ci < fp->ctx->alloca_range_cnt &&
                fp->ctx->alloca_ranges[ci].valid &&
                fp->ctx->alloca_ranges[ci].bits == (uint8_t)dbits) {
                fp_set_def_range(fp, res, dbits,
                                 fp->ctx->alloca_ranges[ci].slo,
                                 fp->ctx->alloca_ranges[ci].shi);
            }
        }
    } else if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits <= 64u) {
            int64_t alo = 0, ahi = 0;
            fp_get_range(fp, ins->operands[0], sbits, &alo, &ahi);
            fp_set_def_range(fp, res, dbits, alo, ahi);
        }
    } else if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits < 64u) {
            int64_t alo = 0, ahi = 0;
            if (fp_get_range(fp, ins->operands[0], sbits, &alo, &ahi) && alo >= 0) {
                fp_set_def_range(fp, res, dbits, alo, ahi);
            } else if (sbits < dbits && sbits <= 62u) {
                fp_set_def_range(fp, res, dbits, 0, (int64_t)((UINT64_C(1) << sbits) - 1u));
            }
        }
    } else if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > dbits && sbits <= 64u) {
            int64_t alo = 0, ahi = 0;
            if (fp_get_range(fp, ins->operands[0], sbits, &alo, &ahi) &&
                alo >= smin && ahi <= smax) {
                fp_set_def_range(fp, res, dbits, alo, ahi);
            }
        }
    } else if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_SUB_OVF_S) &&
               ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        bool ha = fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi);
        bool hb = fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi);
        bool is_ovf = (ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_SUB_OVF_S);
        bool no_ovf = false;
        if (ha || hb) {
            int64_t rlo = 0, rhi = 0;
            bool is_add = (ins->op == PIR_OP_ADD || ins->op == PIR_OP_ADD_OVF_S);
            bool ok = is_add
                ? (gvn_safe_add_i64(alo, blo, &rlo) && gvn_safe_add_i64(ahi, bhi, &rhi))
                : (gvn_safe_sub_i64(alo, bhi, &rlo) && gvn_safe_sub_i64(ahi, blo, &rhi));
            if (ok && rlo >= smin && rhi <= smax) {
                fp_set_def_range(fp, res, dbits, rlo, rhi);
                no_ovf = true;
            }
        }
        if (is_ovf && ins->results[1] != PIR_INVALID_ID && ins->results[1] < fp->nv) {
            fp_set_def_range(fp, ins->results[1], 8u, 0, no_ovf ? 0 : 1);
        }
    } else if ((ins->op == PIR_OP_MUL || ins->op == PIR_OP_MUL_OVF_S) &&
               ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        bool no_ovf = false;
        if (fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi) &&
            fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi)) {
            int64_t xs[2] = { alo, ahi };
            int64_t ys[2] = { blo, bhi };
            int64_t rlo = INT64_MAX, rhi = INT64_MIN;
            bool ok = true;
            for (int xi = 0; xi < 2 && ok; ++xi) {
                for (int yi = 0; yi < 2 && ok; ++yi) {
                    int64_t a = xs[xi], b = ys[yi];
                    uint64_t ua = (a < 0) ? (UINT64_C(0) - (uint64_t)a) : (uint64_t)a;
                    uint64_t ub = (b < 0) ? (UINT64_C(0) - (uint64_t)b) : (uint64_t)b;
                    int64_t p = 0;
                    if (ua != 0u && ub != 0u) {
                        if (ua > UINT64_MAX / ub) { ok = false; break; }
                        uint64_t up = ua * ub;
                        bool neg = (a < 0) != (b < 0);
                        if (!neg) {
                            if (up > (uint64_t)smax) { ok = false; break; }
                            p = (int64_t)up;
                        } else {
                            uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
                            if (up > neg_lim) { ok = false; break; }
                            p = (up == (UINT64_C(1) << 63u)) ? INT64_MIN : -(int64_t)up;
                        }
                    }
                    if (p < rlo) rlo = p;
                    if (p > rhi) rhi = p;
                }
            }
            if (ok && rlo >= smin && rhi <= smax && rlo <= rhi) {
                fp_set_def_range(fp, res, dbits, rlo, rhi);
                no_ovf = true;
            }
        }
        if (ins->op == PIR_OP_MUL_OVF_S &&
            ins->results[1] != PIR_INVALID_ID && ins->results[1] < fp->nv) {
            fp_set_def_range(fp, ins->results[1], 8u, 0, no_ovf ? 0 : 1);
        }
    } else if ((ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_REM_S ||
                ins->op == PIR_OP_DIV_U || ins->op == PIR_OP_REM_U) &&
               ins->operand_count == 2u) {
        int64_t blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi) && blo == bhi) {
            uint64_t cb = (uint64_t)blo & pir_mask_bits(dbits);
            if (cb != 0u) {
                int64_t alo = smin, ahi = smax;
                fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi);
                if (ins->op == PIR_OP_DIV_S) {
                    if (blo > 0) fp_set_def_range(fp, res, dbits, alo / blo, ahi / blo);
                    else if (blo < -1) fp_set_def_range(fp, res, dbits, ahi / blo, alo / blo);
                    else if (blo == -1 && alo > smin) fp_set_def_range(fp, res, dbits, -ahi, -alo);
                } else if (ins->op == PIR_OP_REM_S) {
                    if (blo != smin) {
                        int64_t mag = (blo < 0) ? -blo : blo;
                        int64_t rlo = -(mag - 1), rhi = mag - 1;
                        if (alo >= 0) { rlo = 0; if (ahi < rhi) rhi = ahi; }
                        else if (ahi <= 0) { rhi = 0; if (alo > rlo) rlo = alo; }
                        fp_set_def_range(fp, res, dbits, rlo, rhi);
                    }
                } else if (ins->op == PIR_OP_DIV_U) {
                    if (alo >= 0) {
                        fp_set_def_range(fp, res, dbits,
                                         (int64_t)((uint64_t)alo / cb),
                                         (int64_t)((uint64_t)ahi / cb));
                    } else {
                        uint64_t mq = pir_mask_bits(dbits) / cb;
                        if (mq <= (uint64_t)smax) fp_set_def_range(fp, res, dbits, 0, (int64_t)mq);
                    }
                } else {
                    if (alo >= 0 && (uint64_t)ahi < cb) {
                        fp_set_def_range(fp, res, dbits, alo, ahi);
                    } else if (cb - 1u <= (uint64_t)smax) {
                        fp_set_def_range(fp, res, dbits, 0, (int64_t)(cb - 1u));
                    }
                }
            }
        }
    } else if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
        int64_t blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi) && blo == bhi &&
            blo >= 0 && (uint64_t)blo < (uint64_t)dbits) {
            uint64_t c = (uint64_t)blo;
            int64_t alo = smin, ahi = smax;
            bool ha = fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi);
            if (c == 0u) {
                if (ha) fp_set_def_range(fp, res, dbits, alo, ahi);
            } else if (ha && alo >= 0) {
                fp_set_def_range(fp, res, dbits,
                                 (int64_t)((uint64_t)alo >> c),
                                 (int64_t)((uint64_t)ahi >> c));
            } else {
                fp_set_def_range(fp, res, dbits, 0, (int64_t)(pir_mask_bits(dbits) >> c));
            }
        }
    } else if (ins->op == PIR_OP_SAR && ins->operand_count == 2u) {
        int64_t blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi) && blo == bhi &&
            blo >= 0 && (uint64_t)blo < (uint64_t)dbits) {
            int64_t alo = smin, ahi = smax;
            fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi);
            fp_set_def_range(fp, res, dbits,
                             gvn_sar_i64(alo, (uint32_t)blo),
                             gvn_sar_i64(ahi, (uint32_t)blo));
        }
    } else if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi) &&
            fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi) && blo == bhi &&
            blo >= 0 && (uint64_t)blo < (uint64_t)dbits) {
            uint64_t c = (uint64_t)blo;
            if (c == 0u) {
                fp_set_def_range(fp, res, dbits, alo, ahi);
            } else {
                uint64_t neg_lim = UINT64_C(0) - (uint64_t)smin;
                bool lo_ok = (alo >= 0) ? ((uint64_t)alo <= ((uint64_t)smax >> c))
                                        : ((UINT64_C(0) - (uint64_t)alo) <= (neg_lim >> c));
                bool hi_ok = (ahi >= 0) ? ((uint64_t)ahi <= ((uint64_t)smax >> c))
                                        : ((UINT64_C(0) - (uint64_t)ahi) <= (neg_lim >> c));
                if (lo_ok && hi_ok) {
                    int64_t rlo = (alo >= 0)
                        ? (int64_t)((uint64_t)alo << c)
                        : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)alo) << c));
                    int64_t rhi = (ahi >= 0)
                        ? (int64_t)((uint64_t)ahi << c)
                        : (int64_t)(UINT64_C(0) - ((UINT64_C(0) - (uint64_t)ahi) << c));
                    if (rlo >= smin && rhi <= smax && rlo <= rhi) {
                        fp_set_def_range(fp, res, dbits, rlo, rhi);
                    }
                }
            }
        }
    } else if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        bool ha = fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi);
        bool hb = fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi);
        if (ha && hb && alo >= 0 && ahi <= 1 && blo >= 0 && bhi <= 1) {
            int64_t rlo = (alo == 1 && blo == 1) ? 1 : 0;
            int64_t rhi = (ahi == 0 || bhi == 0) ? 0 : 1;
            fp_set_def_range(fp, res, dbits, rlo, rhi);
        } else if (hb && blo == bhi && blo >= 0) {
            int64_t rhi = blo;
            if (ha && alo >= 0 && ahi < rhi) rhi = ahi;
            fp_set_def_range(fp, res, dbits, 0, rhi);
        } else if (ha && alo == ahi && alo >= 0) {
            int64_t rhi = alo;
            if (hb && blo >= 0 && bhi < rhi) rhi = bhi;
            fp_set_def_range(fp, res, dbits, 0, rhi);
        }
    } else if (ins->op == PIR_OP_OR && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi) &&
            fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi) &&
            alo >= 0 && ahi <= 1 && blo >= 0 && bhi <= 1) {
            int64_t rlo = (alo == 1 || blo == 1) ? 1 : 0;
            int64_t rhi = (ahi == 0 && bhi == 0) ? 0 : 1;
            fp_set_def_range(fp, res, dbits, rlo, rhi);
        }
    } else if (ins->op == PIR_OP_XOR && ins->operand_count == 2u) {
        int64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        if (fp_get_range(fp, ins->operands[0], dbits, &alo, &ahi) &&
            fp_get_range(fp, ins->operands[1], dbits, &blo, &bhi)) {
            if (alo >= 0 && ahi <= 1 && blo == 1 && bhi == 1) {
                fp_set_def_range(fp, res, dbits, 1 - ahi, 1 - alo);
            } else if (blo >= 0 && bhi <= 1 && alo == 1 && ahi == 1) {
                fp_set_def_range(fp, res, dbits, 1 - bhi, 1 - blo);
            }
        }
    } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
        int64_t u_lo = smax, u_hi = smin;
        bool any = false;
        uint32_t saved = fp->undo.len;
        if (fp_apply_cond(fp, ins->operands[0], true, 0)) {
            int64_t tlo = 0, thi = 0;
            fp_eval_op(fp, ins->operands[1], dbits, 0, &tlo, &thi);
            u_lo = tlo; u_hi = thi; any = true;
        }
        fp_undo_to(fp, saved);
        if (fp_apply_cond(fp, ins->operands[0], false, 0)) {
            int64_t flo = 0, fhi = 0;
            fp_eval_op(fp, ins->operands[2], dbits, 0, &flo, &fhi);
            if (!any) { u_lo = flo; u_hi = fhi; any = true; }
            else {
                if (flo < u_lo) u_lo = flo;
                if (fhi > u_hi) u_hi = fhi;
            }
        }
        fp_undo_to(fp, saved);
        if (any && u_lo <= u_hi) {
            fp_set_def_range(fp, res, dbits, u_lo, u_hi);
        }
    }
}

static void fp_join_target(GvnPhiFp *fp, const PirBranchTarget *bt) {
    if (!bt || bt->target >= fp->nb) return;
    if (!fp->blk_reach[bt->target]) {
        fp->blk_reach[bt->target] = true;
        fp->reach_changed = true;
    }
    const PirBlock *tb = &fp->ctx->fn->blocks.data[bt->target];
    uint32_t np = tb->params.len;
    if (np == 0u || bt->arg_count < np) return;
    for (uint32_t k = 0u; k < np; ++k) {
        PirValueId p = tb->params.data[k];
        if (p >= fp->nv || !fp->is_bp[p]) continue;
        uint32_t bits = pir_scalar_int_bits(fp->ctx->fn->values.data[p].type);
        int64_t alo = 0, ahi = 0;
        fp_eval_op(fp, bt->args[k], bits, 0, &alo, &ahi);
        if (fp->next_st[p] == 0u) {
            fp->next_st[p] = 1u;
            fp->next_lo[p] = alo;
            fp->next_hi[p] = ahi;
        } else {
            if (alo < fp->next_lo[p]) fp->next_lo[p] = alo;
            if (ahi > fp->next_hi[p]) fp->next_hi[p] = ahi;
        }
    }
}

static void gvn_analyze_phi_intervals(GvnCtx *ctx) {
    if (!ctx->aggressive || !ctx->ranges || ctx->nvals == 0u || ctx->fn->blocks.len <= 1u) {
        return;
    }
    uint32_t nv = ctx->nvals;
    uint32_t nb = ctx->fn->blocks.len;
    if (nb > 4096u || ctx->fn->insts.len > 65536u) return;

    bool any_phi = false;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &ctx->fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId p = blk->params.data[k];
            if (p < nv) {
                uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                if (bits > 0u && bits <= 64u) { any_phi = true; break; }
            }
        }
        if (any_phi) break;
    }
    if (!any_phi) return;

    GvnPhiFp fp;
    memset(&fp, 0, sizeof(fp));
    fp.ctx        = ctx;
    fp.nv         = nv;
    fp.nb         = nb;
    fp.is_bp      = (uint8_t *)calloc(nv, sizeof(uint8_t));
    fp.phi_st     = (uint8_t *)calloc(nv, sizeof(uint8_t));
    fp.phi_lo     = (int64_t *)calloc(nv, sizeof(int64_t));
    fp.phi_hi     = (int64_t *)calloc(nv, sizeof(int64_t));
    fp.lo_chg     = (uint8_t *)calloc(nv, sizeof(uint8_t));
    fp.hi_chg     = (uint8_t *)calloc(nv, sizeof(uint8_t));
    fp.next_st    = (uint8_t *)calloc(nv, sizeof(uint8_t));
    fp.next_lo    = (int64_t *)calloc(nv, sizeof(int64_t));
    fp.next_hi    = (int64_t *)calloc(nv, sizeof(int64_t));
    fp.blk_reach  = (bool *)calloc(nb, sizeof(bool));
    fp.vr         = (GvnRange *)calloc(nv, sizeof(GvnRange));
    if (!fp.is_bp || !fp.phi_st || !fp.phi_lo || !fp.phi_hi ||
        !fp.lo_chg || !fp.hi_chg || !fp.next_st || !fp.next_lo || !fp.next_hi ||
        !fp.blk_reach || !fp.vr) {
        abort();
    }

    for (uint32_t b = 1u; b < nb; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &ctx->fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId p = blk->params.data[k];
            if (p < nv) {
                uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                if (bits > 0u && bits <= 64u) fp.is_bp[p] = 1u;
            }
        }
    }

    typedef struct {
        PirBlockId b;
        uint32_t   next_child;
        uint32_t   saved_undo;
        bool       entered;
    } FpFrame;
    FpFrame *stk = (FpFrame *)malloc((size_t)nb * sizeof(FpFrame));
    if (!stk) abort();

    fp.blk_reach[0] = true;
    bool converged = false;
    const uint32_t max_iters = 32u;

    for (uint32_t iter = 0u; iter < max_iters; ++iter) {
        memset(fp.vr, 0, (size_t)nv * sizeof(GvnRange));
        memset(fp.next_st, 0, (size_t)nv * sizeof(uint8_t));
        fp.reach_changed = false;
        fp.undo.len = 0u;

        uint32_t sp = 1u;
        stk[0].b          = 0u;
        stk[0].next_child = 0u;
        stk[0].saved_undo = 0u;
        stk[0].entered    = false;

        while (sp > 0u) {
            FpFrame *fr = &stk[sp - 1u];
            PirBlockId b = fr->b;
            if (!fr->entered) {
                fr->entered    = true;
                fr->saved_undo = fp.undo.len;
                bool blk_ok = fp.blk_reach[b];

                /* Apply structural dominating branch facts (unique non-backedge entry from idom). */
                if (blk_ok && b != 0u) {
                    PirBlockId idom = ctx->dom->idom[b];
                    if (idom != PIR_INVALID_ID && idom != b) {
                        const PirBlockIdVec *preds = &ctx->cfg->preds[b];
                        bool saw_idom = false, all_ok = (preds->len > 0u);
                        for (uint32_t pi = 0u; pi < preds->len; ++pi) {
                            PirBlockId p = preds->data[pi];
                            if (p == idom) saw_idom = true;
                            else if (!pir_dom_dominates(ctx->dom, b, p)) { all_ok = false; break; }
                        }
                        if (saw_idom && all_ok) {
                            const PirBlock *ib = &ctx->fn->blocks.data[idom];
                            if (ib->insts.len > 0u) {
                                const PirInst *iterm = &ctx->fn->insts.data[ib->insts.data[ib->insts.len - 1u]];
                                if (iterm->op == PIR_OP_BR && iterm->operand_count >= 1u &&
                                    iterm->targets[0].target != iterm->targets[1].target) {
                                    if (iterm->targets[0].target == b) {
                                        blk_ok = fp_apply_cond(&fp, iterm->operands[0], true, 0);
                                    } else if (iterm->targets[1].target == b) {
                                        blk_ok = fp_apply_cond(&fp, iterm->operands[0], false, 0);
                                    }
                                }
                            }
                        }
                    }
                }

                if (blk_ok) {
                    const PirBlock *blk = &ctx->fn->blocks.data[b];
                    /* Seed block parameters from current fixed-point intervals (never treat
                     * an unseeded block parameter as TOP/full-range!). */
                    for (uint32_t k = 0u; k < blk->params.len; ++k) {
                        PirValueId p = blk->params.data[k];
                        if (p < nv && fp.is_bp[p]) {
                            uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                            if (fp.phi_st[p] == 1u) {
                                fp_set_def_range(&fp, p, bits, fp.phi_lo[p], fp.phi_hi[p]);
                            } else if (fp.next_st[p] == 1u) {
                                fp_set_def_range(&fp, p, bits, fp.next_lo[p], fp.next_hi[p]);
                            } else {
                                blk_ok = false;
                                break;
                            }
                        }
                    }
                }
                if (blk_ok) {
                    const PirBlock *blk = &ctx->fn->blocks.data[b];
                    /* Evaluate instructions. */
                    uint32_t ni = blk->insts.len;
                    for (uint32_t j = 0u; j < ni; ++j) {
                        const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[j]];
                        if (j + 1u == ni) {
                            /* Terminator edge propagation. */
                            if (ins->op == PIR_OP_BR && ins->operand_count >= 1u) {
                                for (uint32_t ti = 0u; ti < 2u; ++ti) {
                                    uint32_t eu = fp.undo.len;
                                    if (fp_apply_cond(&fp, ins->operands[0], ti == 0u, 0)) {
                                        fp_join_target(&fp, &ins->targets[ti]);
                                    }
                                    fp_undo_to(&fp, eu);
                                }
                            } else if (ins->op == PIR_OP_SWITCH && ins->operand_count >= 1u) {
                                uint32_t sbits = pir_scalar_int_bits(ins->ty);
                                int64_t slo = 0, shi = 0;
                                bool has_sw = (sbits > 0u && sbits <= 64u) &&
                                              fp_get_range(&fp, ins->operands[0], sbits, &slo, &shi);
                                bool def_impossible = false;
                                for (uint32_t ci = 0u; ci < ins->switch_case_count; ++ci) {
                                    const PirSwitchCase *sc = &ins->switch_cases[ci];
                                    if (has_sw && !sc->is_range && sc->lo_hi == 0u) {
                                        uint64_t raw = sc->lo_neg ? (UINT64_C(0) - sc->lo_lo) : sc->lo_lo;
                                        int64_t cv = pir_sext_bits(raw & pir_mask_bits(sbits), sbits);
                                        if (cv < slo || cv > shi) continue;
                                        if (slo == shi && slo == cv) def_impossible = true;
                                        uint32_t eu = fp.undo.len;
                                        if (ins->operands[0].kind != PIR_OPER_VAL ||
                                            fp_narrow(&fp, resolve_alias(ctx, ins->operands[0].u.val), sbits, cv, cv)) {
                                            fp_join_target(&fp, &sc->target);
                                        }
                                        fp_undo_to(&fp, eu);
                                    } else {
                                        fp_join_target(&fp, &sc->target);
                                    }
                                }
                                if (!def_impossible) {
                                    fp_join_target(&fp, &ins->targets[0]);
                                }
                            } else {
                                uint32_t nt = pir_inst_target_count(ins);
                                for (uint32_t ti = 0u; ti < nt; ++ti) {
                                    fp_join_target(&fp, pir_inst_target_const(ins, ti));
                                }
                            }
                        } else {
                            fp_eval_inst(&fp, ins);
                        }
                    }
                } else {
                    /* Skip dominated subtree if this block is not reachable on this iteration. */
                    fr->next_child = ctx->dom->children[b].len;
                }
            }
            if (fr->next_child < ctx->dom->children[b].len) {
                PirBlockId child = ctx->dom->children[b].data[fr->next_child++];
                stk[sp].b          = child;
                stk[sp].next_child = 0u;
                stk[sp].saved_undo = 0u;
                stk[sp].entered    = false;
                sp++;
            } else {
                fp_undo_to(&fp, fr->saved_undo);
                sp--;
            }
        }

        /* Monotone join + per-bound widening into next iteration's fixed-point state. */
        bool iter_changed = fp.reach_changed;
        for (uint32_t v = 0u; v < nv; ++v) {
            if (!fp.is_bp[v] || fp.next_st[v] == 0u) continue;
            uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[v].type);
            int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
            if (fp.phi_st[v] == 0u) {
                fp.phi_st[v] = 1u;
                fp.phi_lo[v] = fp.next_lo[v];
                fp.phi_hi[v] = fp.next_hi[v];
                iter_changed = true;
            } else {
                int64_t ulo = (fp.next_lo[v] < fp.phi_lo[v]) ? fp.next_lo[v] : fp.phi_lo[v];
                int64_t uhi = (fp.next_hi[v] > fp.phi_hi[v]) ? fp.next_hi[v] : fp.phi_hi[v];
                if (ulo < fp.phi_lo[v]) {
                    if (fp.lo_chg[v] < 255u) fp.lo_chg[v]++;
                    if (fp.lo_chg[v] >= 3u) ulo = smin;
                }
                if (uhi > fp.phi_hi[v]) {
                    if (fp.hi_chg[v] < 255u) fp.hi_chg[v]++;
                    if (fp.hi_chg[v] >= 3u) uhi = smax;
                }
                if (ulo != fp.phi_lo[v] || uhi != fp.phi_hi[v]) {
                    fp.phi_lo[v] = ulo;
                    fp.phi_hi[v] = uhi;
                    iter_changed = true;
                }
            }
        }
        if (!iter_changed) {
            converged = true;
            break;
        }
    }

    /* ONLY publish ranges after an exact, verified post-fixed-point! */
    if (converged) {
        for (uint32_t b = 1u; b < nb; ++b) {
            if (!fp.blk_reach[b]) continue;
            const PirBlock *blk = &ctx->fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                PirValueId p = blk->params.data[k];
                if (p >= nv || !fp.is_bp[p] || fp.phi_st[p] != 1u) continue;
                uint32_t bits = pir_scalar_int_bits(ctx->fn->values.data[p].type);
                int64_t smin = gvn_smin(bits), smax = gvn_smax(bits);
                if (fp.phi_lo[p] <= fp.phi_hi[p] &&
                    (fp.phi_lo[p] > smin || fp.phi_hi[p] < smax)) {
                    gvn_narrow_range(ctx, p, bits, fp.phi_lo[p], fp.phi_hi[p]);
                }
            }
        }
    }

    free(stk);
    PIR_VEC_FREE(&fp.undo);
    free(fp.vr);
    free(fp.blk_reach);
    free(fp.next_hi);
    free(fp.next_lo);
    free(fp.next_st);
    free(fp.hi_chg);
    free(fp.lo_chg);
    free(fp.phi_hi);
    free(fp.phi_lo);
    free(fp.phi_st);
    free(fp.is_bp);
}

/* Return true if signed modular byte-offset difference d = (p2 - p1) in [dlo, dhi]
 * guarantees [p1, p1 + sz1) and [p2, p2 + sz2) are disjoint modulo 2^pbits. */
static bool gvn_diff_range_disjoint(int64_t dlo, int64_t dhi,
                                    uint32_t sz1, uint32_t sz2, uint32_t pbits) {
    if (dlo > dhi || sz1 == 0u || sz2 == 0u) return false;
    if (pbits == 64u) {
        /* sz1, sz2 are uint32_t (< 2^32), so dhi <= INT64_MAX < 2^64 - sz2. */
        if (dlo >= (int64_t)sz1) return true;
        if (dhi <= -(int64_t)sz2 && dlo >= -INT64_MAX) return true;
        return false;
    }
    if (pbits == 32u || pbits == 16u) {
        uint64_t mod = UINT64_C(1) << pbits;
        if ((uint64_t)sz1 >= (mod >> 1u) || (uint64_t)sz2 >= (mod >> 1u)) return false;
        int64_t max_pos = (int64_t)(mod - (uint64_t)sz2);
        int64_t max_neg = (int64_t)(mod - (uint64_t)sz1);
        if (dlo >= (int64_t)sz1 && dhi <= max_pos) return true;
        if (dhi <= -(int64_t)sz2 && dlo >= -max_neg) return true;
        return false;
    }
    return false;
}

typedef struct {
    PirOperand base;
    int64_t    lo;
    int64_t    hi;
} GvnPtrStep;

/* Collect ancestor chain (base, [lo, hi]) by walking up to 4 ptr_add/copy steps
 * whose byte offset has a known signed range in pbits. */
static uint32_t gvn_collect_ptr_chain(GvnCtx *ctx, PirOperand p, uint32_t pbits,
                                      GvnPtrStep *steps, uint32_t max_steps) {
    uint32_t n = 0u;
    if (p.kind == PIR_OPER_VAL && p.u.val < ctx->nvals) {
        p.u.val = resolve_alias(ctx, p.u.val);
    }
    int64_t cur_lo = 0, cur_hi = 0;
    steps[n].base = p;
    steps[n].lo   = 0;
    steps[n].hi   = 0;
    n++;

    int64_t smin = gvn_smin(pbits), smax = gvn_smax(pbits);
    PirOperand cur = p;
    for (uint32_t s = 0u; s < 4u && n < max_steps; ++s) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= ctx->nvals) break;
        PirInstId did = ctx->fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID) break;
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
            cur = d->operands[0];
            if (cur.kind == PIR_OPER_VAL && cur.u.val < ctx->nvals) {
                cur.u.val = resolve_alias(ctx, cur.u.val);
            }
            steps[n].base = cur;
            steps[n].lo   = cur_lo;
            steps[n].hi   = cur_hi;
            n++;
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            pir_scalar_int_bits(d->ty) == pbits) {
            int64_t dlo = smin, dhi = smax;
            if (!gvn_get_srange(ctx, d->operands[1], pbits, &dlo, &dhi) &&
                !gvn_static_val_range(ctx, d->operands[1], pbits, &dlo, &dhi, 0)) {
                break;
            }
            int64_t nlo = 0, nhi = 0;
            if (!gvn_safe_add_i64(cur_lo, dlo, &nlo) ||
                !gvn_safe_add_i64(cur_hi, dhi, &nhi) ||
                nlo < smin || nhi > smax) {
                break;
            }
            cur_lo = nlo;
            cur_hi = nhi;
            cur = d->operands[0];
            if (cur.kind == PIR_OPER_VAL && cur.u.val < ctx->nvals) {
                cur.u.val = resolve_alias(ctx, cur.u.val);
            }
            steps[n].base = cur;
            steps[n].lo   = cur_lo;
            steps[n].hi   = cur_hi;
            n++;
            continue;
        }
        break;
    }
    return n;
}

/* Try to prove signed difference range [dlo, dhi] for (off2 - off1) mod 2^pbits
 * when off1 and off2 share a common variable subterm (e.g. off1 = v, off2 = v + delta,
 * or off1 = shl(i, s), off2 = shl(add(i, half), s)). */
static bool gvn_offset_diff_range(GvnCtx *ctx, PirOperand off1, PirOperand off2,
                                  uint32_t pbits, int64_t *dlo_out, int64_t *dhi_out) {
    int64_t smin = gvn_smin(pbits), smax = gvn_smax(pbits);
    if (off1.kind == PIR_OPER_VAL && off1.u.val < ctx->nvals) off1.u.val = resolve_alias(ctx, off1.u.val);
    if (off2.kind == PIR_OPER_VAL && off2.u.val < ctx->nvals) off2.u.val = resolve_alias(ctx, off2.u.val);
    if (pir_operand_eq_exact(off1, off2)) {
        *dlo_out = 0;
        *dhi_out = 0;
        return true;
    }

    /* Case 1: off2 = add/sub(off1, delta) or off1 = add/sub(off2, delta) */
    for (int dir = 0; dir < 2; ++dir) {
        PirOperand o_a = (dir == 0) ? off1 : off2;
        PirOperand o_b = (dir == 0) ? off2 : off1;
        if (o_b.kind != PIR_OPER_VAL || o_b.u.val >= ctx->nvals) continue;
        PirInstId bid = ctx->fn->values.data[o_b.u.val].def_inst;
        if (bid == PIR_INVALID_ID) continue;
        const PirInst *bd = &ctx->fn->insts.data[bid];
        if ((bd->op == PIR_OP_ADD || bd->op == PIR_OP_SUB) && bd->operand_count == 2u &&
            pir_scalar_int_bits(bd->ty) == pbits) {
            PirOperand delta_op;
            bool is_neg = false;
            bool matched = false;
            if (pir_operand_eq_exact(bd->operands[0], o_a)) {
                delta_op = bd->operands[1];
                is_neg   = (bd->op == PIR_OP_SUB);
                matched  = true;
            } else if (bd->op == PIR_OP_ADD && pir_operand_eq_exact(bd->operands[1], o_a)) {
                delta_op = bd->operands[0];
                is_neg   = false;
                matched  = true;
            }
            if (matched) {
                int64_t rlo = smin, rhi = smax;
                if (gvn_get_srange(ctx, delta_op, pbits, &rlo, &rhi) ||
                    gvn_static_val_range(ctx, delta_op, pbits, &rlo, &rhi, 0)) {
                    bool flip = (dir == 1) ^ is_neg;
                    if (flip) {
                        if (rlo == INT64_MIN || rhi == INT64_MIN) continue;
                        *dlo_out = -rhi;
                        *dhi_out = -rlo;
                    } else {
                        *dlo_out = rlo;
                        *dhi_out = rhi;
                    }
                    return true;
                }
            }
        }
    }

    /* Case 2: off1 = shl(i1, s), off2 = shl(i2, s) with same shift s in 1..3. */
    if (off1.kind == PIR_OPER_VAL && off2.kind == PIR_OPER_VAL &&
        off1.u.val < ctx->nvals && off2.u.val < ctx->nvals) {
        PirInstId id1 = ctx->fn->values.data[off1.u.val].def_inst;
        PirInstId id2 = ctx->fn->values.data[off2.u.val].def_inst;
        if (id1 != PIR_INVALID_ID && id2 != PIR_INVALID_ID) {
            const PirInst *d1 = &ctx->fn->insts.data[id1];
            const PirInst *d2 = &ctx->fn->insts.data[id2];
            uint64_t s1 = 0u, s2 = 0u;
            if (d1->op == PIR_OP_SHL && d2->op == PIR_OP_SHL &&
                d1->operand_count == 2u && d2->operand_count == 2u &&
                pir_scalar_int_bits(d1->ty) == pbits && pir_scalar_int_bits(d2->ty) == pbits &&
                get_int_const(ctx, d1->operands[1], pbits, &s1) &&
                get_int_const(ctx, d2->operands[1], pbits, &s2) &&
                s1 == s2 && s1 >= 1u && s1 <= 3u) {
                PirOperand idx1 = d1->operands[0];
                PirOperand idx2 = d2->operands[0];
                int64_t ilo = 0, ihi = 0;
                bool got_idiff = gvn_offset_diff_range(ctx, idx1, idx2, pbits, &ilo, &ihi);
                /* Also handle sext/zext.i64(i32) -> sext/zext.i64(add/sub.i32(x, half)) when non-wrapping. */
                if (!got_idiff && pbits == 64u &&
                    idx1.kind == PIR_OPER_VAL && idx2.kind == PIR_OPER_VAL &&
                    idx1.u.val < ctx->nvals && idx2.u.val < ctx->nvals) {
                    const PirInst *e1 = gvn_def_inst_op(ctx, idx1);
                    const PirInst *e2 = gvn_def_inst_op(ctx, idx2);
                    if (e1 && e2 && e1->op == e2->op &&
                        (e1->op == PIR_OP_SEXT || e1->op == PIR_OP_ZEXT) &&
                        e1->operand_count == 1u && e2->operand_count == 1u &&
                        pir_scalar_int_bits(e1->operands[0].type) == 32u &&
                        pir_scalar_int_bits(e2->operands[0].type) == 32u) {
                        PirOperand a32 = e1->operands[0];
                        PirOperand b32 = e2->operands[0];
                        if (a32.kind == PIR_OPER_VAL && a32.u.val < ctx->nvals) a32.u.val = resolve_alias(ctx, a32.u.val);
                        if (b32.kind == PIR_OPER_VAL && b32.u.val < ctx->nvals) b32.u.val = resolve_alias(ctx, b32.u.val);
                        for (int dir = 0; dir < 2 && !got_idiff; ++dir) {
                            PirOperand oa = (dir == 0) ? a32 : b32;
                            PirOperand ob = (dir == 0) ? b32 : a32;
                            const PirInst *abd = gvn_def_inst_op(ctx, ob);
                            if (!abd || (abd->op != PIR_OP_ADD && abd->op != PIR_OP_SUB) ||
                                abd->operand_count != 2u || pir_scalar_int_bits(abd->ty) != 32u) {
                                continue;
                            }
                            PirOperand dop;
                            bool is_neg = false;
                            bool ok_m = false;
                            if (pir_operand_eq_exact(abd->operands[0], oa)) {
                                dop = abd->operands[1]; is_neg = (abd->op == PIR_OP_SUB); ok_m = true;
                            } else if (abd->op == PIR_OP_ADD && pir_operand_eq_exact(abd->operands[1], oa)) {
                                dop = abd->operands[0]; is_neg = false; ok_m = true;
                            }
                            if (!ok_m) continue;
                            int64_t xlo = INT32_MIN, xhi = INT32_MAX;
                            int64_t dlo32 = INT32_MIN, dhi32 = INT32_MAX;
                            bool got_d = gvn_get_srange(ctx, dop, 32u, &dlo32, &dhi32) ||
                                         gvn_static_val_range(ctx, dop, 32u, &dlo32, &dhi32, 0);
                            if (!got_d) continue;
                            bool got_x = gvn_get_srange(ctx, oa, 32u, &xlo, &xhi);
                            bool no_wrap = false;
                            if (e1->op == PIR_OP_SEXT) {
                                if ((abd->flags & PIR_FLAG_UNSAFE_S) != 0u) {
                                    no_wrap = true;
                                } else if (got_x) {
                                    int64_t slo = is_neg ? (xlo - dhi32) : (xlo + dlo32);
                                    int64_t shi = is_neg ? (xhi - dlo32) : (xhi + dhi32);
                                    if (slo >= INT32_MIN && shi <= INT32_MAX) no_wrap = true;
                                }
                            } else {
                                if ((abd->flags & PIR_FLAG_UNSAFE_U) != 0u && dlo32 >= 0) {
                                    no_wrap = true;
                                } else if (got_x && xlo >= 0 && dlo32 >= 0) {
                                    int64_t slo = is_neg ? (xlo - dhi32) : (xlo + dlo32);
                                    int64_t shi = is_neg ? (xhi - dlo32) : (xhi + dhi32);
                                    if (slo >= 0 && shi <= INT64_C(0xFFFFFFFF)) no_wrap = true;
                                }
                            }
                            if (no_wrap) {
                                bool flip = (dir == 1) ^ is_neg;
                                ilo = flip ? -dhi32 : dlo32;
                                ihi = flip ? -dlo32 : dhi32;
                                got_idiff = true;
                            }
                        }
                    }
                }
                if (got_idiff) {
                    int64_t factor = INT64_C(1) << s1;
                    if (ilo >= smin / factor && ihi <= smax / factor) {
                        *dlo_out = ilo * factor;
                        *dhi_out = ihi * factor;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool gvn_ptr_unknown_not_truncated(const PirFunction *fn, const PirPtrInfo *u) {
    if (u->kind != PIR_PTR_UNKNOWN || u->obj_id == PIR_INVALID_ID ||
        u->obj_id >= fn->values.len) {
        return true;
    }
    PirInstId did = fn->values.data[u->obj_id].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return true;
    const PirInst *d = &fn->insts.data[did];
    return d->op != PIR_OP_PTR_ADD && d->op != PIR_OP_COPY &&
           d->op != PIR_OP_ALLOCA_PTR && d->op != PIR_OP_ALLOCA_DYN &&
           !pir_inst_is_ptr_bitcast(d);
}

static bool gvn_peel_const_ptr_base(GvnCtx *ctx, PirOperand p, uint32_t pbits,
                                    PirOperand *base_out, int64_t *off_out) {
    int64_t smin = gvn_smin(pbits), smax = gvn_smax(pbits);
    int64_t acc = 0;
    if (p.kind == PIR_OPER_VAL && p.u.val < ctx->nvals) p.u.val = resolve_alias(ctx, p.u.val);
    for (uint32_t s = 0u; s < 4u; ++s) {
        if (p.kind != PIR_OPER_VAL || p.u.val >= ctx->nvals) break;
        const PirInst *d = gvn_def_inst_op(ctx, p);
        if (!d) break;
        if ((d->op == PIR_OP_COPY && d->operand_count == 1u) || pir_inst_is_ptr_bitcast(d)) {
            p = d->operands[0];
            if (p.kind == PIR_OPER_VAL && p.u.val < ctx->nvals) p.u.val = resolve_alias(ctx, p.u.val);
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            pir_scalar_int_bits(d->ty) == pbits) {
            uint64_t cu = 0u;
            if (!get_int_const(ctx, d->operands[1], pbits, &cu)) break;
            int64_t cs = pir_sext_bits(cu, pbits);
            int64_t nacc = 0;
            if (!gvn_safe_add_i64(acc, cs, &nacc) || nacc < smin || nacc > smax) break;
            acc = nacc;
            p = d->operands[0];
            if (p.kind == PIR_OPER_VAL && p.u.val < ctx->nvals) p.u.val = resolve_alias(ctx, p.u.val);
            continue;
        }
        break;
    }
    *base_out = p;
    *off_out  = acc;
    return true;
}

/* Prove two memory accesses [p1, p1+sz1) and [p2, p2+sz2) are disjoint using
 * pir_alias_query_cached, non-captured alloca provenance, OR GVN's dominator-tree
 * range analysis on shared-base ptr_adds. */
static bool gvn_ptrs_disjoint(GvnCtx *ctx, PirOperand p1, const PirPtrInfo *pi1, uint32_t sz1,
                              PirOperand p2, const PirPtrInfo *pi2, uint32_t sz2) {
    if (!ctx->target || sz1 == 0u || sz2 == 0u) return false;
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    if (pir_alias_query_cached(ctx->mod, p1, pi1, sz1, p2, pi2, sz2, ptr_bytes) == PIR_ALIAS_NO) {
        return true;
    }
    if (ctx->non_cap) {
        if (pi1->kind == PIR_PTR_ALLOCA && pi1->obj_id < ctx->non_cap_cap &&
            ctx->non_cap[pi1->obj_id] &&
            !(pi2->kind == PIR_PTR_ALLOCA && pi2->obj_id == pi1->obj_id) &&
            gvn_ptr_unknown_not_truncated(ctx->fn, pi2)) {
            return true;
        }
        if (pi2->kind == PIR_PTR_ALLOCA && pi2->obj_id < ctx->non_cap_cap &&
            ctx->non_cap[pi2->obj_id] &&
            !(pi1->kind == PIR_PTR_ALLOCA && pi1->obj_id == pi2->obj_id) &&
            gvn_ptr_unknown_not_truncated(ctx->fn, pi1)) {
            return true;
        }
    }
    uint32_t pbits = (uint32_t)ptr_bytes * 8u;
    if (pbits != 64u && pbits != 32u && pbits != 16u) return false;

    /* 1) Common-ancestor ptr_add chain comparison (covers ptr_add(base, off) vs base,
     *    and ptr_add(base, off1) vs ptr_add(base, off2) with known ranges). */
    GvnPtrStep c1[5], c2[5];
    uint32_t n1 = gvn_collect_ptr_chain(ctx, p1, pbits, c1, 5u);
    uint32_t n2 = gvn_collect_ptr_chain(ctx, p2, pbits, c2, 5u);
    for (uint32_t i1 = 0u; i1 < n1; ++i1) {
        for (uint32_t i2 = 0u; i2 < n2; ++i2) {
            if (pir_operand_eq_exact(c1[i1].base, c2[i2].base)) {
                int64_t dlo = 0, dhi = 0;
                if (gvn_safe_sub_i64(c2[i2].lo, c1[i1].hi, &dlo) &&
                    gvn_safe_sub_i64(c2[i2].hi, c1[i1].lo, &dhi) &&
                    gvn_diff_range_disjoint(dlo, dhi, sz1, sz2, pbits)) {
                    return true;
                }
            }
        }
    }

    /* 2) Shared base (up to constant ptr_add offsets C1, C2) with symbolic offset difference
     *    (e.g. ptr_add(base, shl(i, 2)) vs ptr_add(base, shl(i + half, 2)), or reassociated
     *    ptr_add(ptr_add(base, C1), off) vs ptr_add(ptr_add(base, C2), off)). */
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL &&
        p1.u.val < ctx->nvals && p2.u.val < ctx->nvals) {
        const PirInst *d1 = gvn_def_inst_op(ctx, p1);
        const PirInst *d2 = gvn_def_inst_op(ctx, p2);
        if (d1 && d2 && d1->op == PIR_OP_PTR_ADD && d2->op == PIR_OP_PTR_ADD &&
            d1->operand_count == 2u && d2->operand_count == 2u &&
            pir_scalar_int_bits(d1->ty) == pbits && pir_scalar_int_bits(d2->ty) == pbits) {
            PirOperand b1, b2;
            int64_t bc1 = 0, bc2 = 0;
            gvn_peel_const_ptr_base(ctx, d1->operands[0], pbits, &b1, &bc1);
            gvn_peel_const_ptr_base(ctx, d2->operands[0], pbits, &b2, &bc2);
            if (pir_operand_eq_exact(b1, b2)) {
                int64_t dlo = 0, dhi = 0;
                if (gvn_offset_diff_range(ctx, d1->operands[1], d2->operands[1], pbits, &dlo, &dhi)) {
                    int64_t cdiff = 0, tlo = 0, thi = 0;
                    int64_t smin = gvn_smin(pbits), smax = gvn_smax(pbits);
                    if (gvn_safe_sub_i64(bc2, bc1, &cdiff) &&
                        gvn_safe_add_i64(dlo, cdiff, &tlo) &&
                        gvn_safe_add_i64(dhi, cdiff, &thi) &&
                        tlo >= smin && thi <= smax &&
                        gvn_diff_range_disjoint(tlo, thi, sz1, sz2, pbits)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool gvn_align_compatible(uint32_t prior_align, uint32_t load_align) {
    return load_align == prior_align || load_align <= 1u ||
           (prior_align > 0u && prior_align >= load_align);
}

static void gvn_mem_load_push(GvnCtx *ctx, GvnActiveLoad e) {
    uint32_t old_len = ctx->mem_loads.len;
    GvnMemLoadUndo u;
    memset(&u, 0, sizeof(u));
    u.idx      = old_len;
    u.prev_len = old_len;
    PIR_VEC_PUSH(&ctx->mem_load_undo, u);
    PIR_VEC_PUSH(&ctx->mem_loads, e);
}

static void gvn_mem_load_kill(GvnCtx *ctx, uint32_t idx) {
    uint32_t old_len = ctx->mem_loads.len;
    GvnMemLoadUndo u;
    u.idx      = idx;
    u.prev_len = old_len;
    u.prev     = ctx->mem_loads.data[idx];
    PIR_VEC_PUSH(&ctx->mem_load_undo, u);
    if (idx + 1u < old_len) {
        ctx->mem_loads.data[idx] = ctx->mem_loads.data[old_len - 1u];
    }
    ctx->mem_loads.len = old_len - 1u;
}

static void gvn_mem_load_undo_to(GvnCtx *ctx, uint32_t target_undo_len) {
    while (ctx->mem_load_undo.len > target_undo_len) {
        ctx->mem_load_undo.len--;
        GvnMemLoadUndo u = ctx->mem_load_undo.data[ctx->mem_load_undo.len];
        if (u.idx == u.prev_len) {
            ctx->mem_loads.len = u.prev_len;
        } else {
            if (u.idx + 1u < u.prev_len) {
                ctx->mem_loads.data[u.prev_len - 1u] = ctx->mem_loads.data[u.idx];
            }
            ctx->mem_loads.data[u.idx] = u.prev;
            ctx->mem_loads.len = u.prev_len;
        }
    }
}

static void gvn_mem_store_push(GvnCtx *ctx, GvnActiveStore e) {
    uint32_t old_len = ctx->mem_stores.len;
    GvnMemStoreUndo u;
    memset(&u, 0, sizeof(u));
    u.idx      = old_len;
    u.prev_len = old_len;
    PIR_VEC_PUSH(&ctx->mem_store_undo, u);
    PIR_VEC_PUSH(&ctx->mem_stores, e);
}

static void gvn_mem_store_kill(GvnCtx *ctx, uint32_t idx) {
    uint32_t old_len = ctx->mem_stores.len;
    GvnMemStoreUndo u;
    u.idx      = idx;
    u.prev_len = old_len;
    u.prev     = ctx->mem_stores.data[idx];
    PIR_VEC_PUSH(&ctx->mem_store_undo, u);
    if (idx + 1u < old_len) {
        ctx->mem_stores.data[idx] = ctx->mem_stores.data[old_len - 1u];
    }
    ctx->mem_stores.len = old_len - 1u;
}

static void gvn_mem_store_undo_to(GvnCtx *ctx, uint32_t target_undo_len) {
    while (ctx->mem_store_undo.len > target_undo_len) {
        ctx->mem_store_undo.len--;
        GvnMemStoreUndo u = ctx->mem_store_undo.data[ctx->mem_store_undo.len];
        if (u.idx == u.prev_len) {
            ctx->mem_stores.len = u.prev_len;
        } else {
            if (u.idx + 1u < u.prev_len) {
                ctx->mem_stores.data[u.prev_len - 1u] = ctx->mem_stores.data[u.idx];
            }
            ctx->mem_stores.data[u.idx] = u.prev;
            ctx->mem_stores.len = u.prev_len;
        }
    }
}

static void gvn_mem_clear_all(GvnCtx *ctx) {
    while (ctx->mem_loads.len > 0u) {
        gvn_mem_load_kill(ctx, ctx->mem_loads.len - 1u);
    }
    while (ctx->mem_stores.len > 0u) {
        gvn_mem_store_kill(ctx, ctx->mem_stores.len - 1u);
    }
}

static bool gvn_tbaa_disjoint(PirOperand p1, const PirPtrInfo *pi1, uint32_t sz1, uint8_t tbaa1,
                              PirOperand p2, const PirPtrInfo *pi2, uint32_t sz2, uint8_t tbaa2) {
    if (!pir_tbaa_noalias(tbaa1, tbaa2)) return false;
    /* Never override proven same-address overlap (e.g. stack-slot reuse or union punning). */
    if (pir_operand_eq_exact(p1, p2)) return false;
    if (pi1 && pi2 && pi1->kind == PIR_PTR_ALLOCA && pi2->kind == PIR_PTR_ALLOCA &&
        pi1->obj_id == pi2->obj_id && pi1->has_offset && pi2->has_offset) {
        int64_t a0 = pi1->offset, a1 = a0 + (int64_t)sz1;
        int64_t b0 = pi2->offset, b1 = b0 + (int64_t)sz2;
        if (a0 < b1 && b0 < a1) return false;
    }
    return true;
}

static void gvn_mem_kill_clobbered(GvnCtx *ctx, PirOperand st_ptr,
                                   const PirPtrInfo *st_pi, uint32_t ssz,
                                   uint8_t st_tbaa) {
    uint32_t lk = 0u;
    while (lk < ctx->mem_loads.len) {
        if (gvn_tbaa_disjoint(ctx->mem_loads.data[lk].ptr,
                              &ctx->mem_loads.data[lk].ptr_info,
                              ctx->mem_loads.data[lk].size,
                              ctx->mem_loads.data[lk].tbaa,
                              st_ptr, st_pi, ssz, st_tbaa) ||
            gvn_ptrs_disjoint(ctx, ctx->mem_loads.data[lk].ptr,
                              &ctx->mem_loads.data[lk].ptr_info,
                              ctx->mem_loads.data[lk].size,
                              st_ptr, st_pi, ssz)) {
            lk++;
        } else {
            gvn_mem_load_kill(ctx, lk);
        }
    }
    uint32_t sk = 0u;
    while (sk < ctx->mem_stores.len) {
        if (gvn_tbaa_disjoint(ctx->mem_stores.data[sk].ptr,
                              &ctx->mem_stores.data[sk].ptr_info,
                              ctx->mem_stores.data[sk].size,
                              ctx->mem_stores.data[sk].tbaa,
                              st_ptr, st_pi, ssz, st_tbaa) ||
            gvn_ptrs_disjoint(ctx, ctx->mem_stores.data[sk].ptr,
                              &ctx->mem_stores.data[sk].ptr_info,
                              ctx->mem_stores.data[sk].size,
                              st_ptr, st_pi, ssz)) {
            sk++;
        } else {
            gvn_mem_store_kill(ctx, sk);
        }
    }
}

/* Precompute per-block memory write/barrier summaries for scoped dom-tree memory GVN.
 * Uses the exact same pir_inst_effects predicate as intra-block memory GVN. */
static void gvn_build_blk_mem_summary(GvnCtx *ctx) {
    uint32_t nblk = ctx->fn->blocks.len;
    ctx->blk_has_mem_barrier = (bool *)calloc(nblk, sizeof(bool));
    ctx->blk_store_off       = (uint32_t *)calloc(nblk, sizeof(uint32_t));
    ctx->blk_store_cnt       = (uint32_t *)calloc(nblk, sizeof(uint32_t));
    if (!ctx->blk_has_mem_barrier || !ctx->blk_store_off || !ctx->blk_store_cnt) abort();

    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    PirInstId tmp_stores[32];
    for (uint32_t b = 0u; b < nblk; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &ctx->fn->blocks.data[b];
        bool barrier = false;
        uint32_t scnt = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &ctx->fn->insts.data[iid];
            uint32_t meff = pir_inst_effects(ctx->mod, ctx->fn, ins);
            if (ins->op == PIR_OP_STORE) {
                uint32_t ssz = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                if ((meff & PIR_EFF_MEM_BARRIER) != 0u || ssz == 0u ||
                    ins->operand_count < 2u || scnt >= 32u) {
                    barrier = true;
                    break;
                }
                tmp_stores[scnt++] = iid;
            } else if (ins->op == PIR_OP_LOAD) {
                if ((meff & PIR_EFF_MEM_BARRIER) != 0u) {
                    barrier = true;
                    break;
                }
            } else if ((meff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                barrier = true;
                break;
            }
        }
        if (barrier) {
            ctx->blk_has_mem_barrier[b] = true;
        } else if (scnt > 0u) {
            ctx->blk_store_off[b] = ctx->blk_store_iids.len;
            ctx->blk_store_cnt[b] = scnt;
            for (uint32_t k = 0u; k < scnt; ++k) {
                PIR_VEC_PUSH(&ctx->blk_store_iids, tmp_stores[k]);
            }
        }
    }
}

/* Filter inherited active loads & stores from idom(b) on entry to block b.
 * Must run BEFORE applying b's branch/phi ranges so ctx->ranges reflects only
 * facts holding at idom(b) (which strictly dominates every intermediate block). */
static void gvn_mem_enter_block(GvnCtx *ctx, PirBlockId b) {
    if (!ctx->blk_has_mem_barrier || b >= ctx->cfg->num_blocks) {
        gvn_mem_clear_all(ctx);
        return;
    }
    PirBlockId idom = ctx->dom->idom[b];
    if (idom == PIR_INVALID_ID || idom >= ctx->cfg->num_blocks) {
        gvn_mem_clear_all(ctx);
        return;
    }
    const PirBlockIdVec *preds = &ctx->cfg->preds[b];
    uint32_t reach_preds = 0u;
    bool all_preds_are_idom = true;
    for (uint32_t pi = 0u; pi < preds->len; ++pi) {
        PirBlockId p = preds->data[pi];
        if (p < ctx->cfg->num_blocks && ctx->cfg->reachable[p]) {
            reach_preds++;
            if (p != idom) all_preds_are_idom = false;
        }
    }
    if (reach_preds == 0u) {
        gvn_mem_clear_all(ctx);
        return;
    }
    /* Case A: every reachable predecessor of b is idom(b) directly with zero
     * intervening instructions — inherit 100% of idom(b)'s active memory state. */
    if (all_preds_are_idom) {
        return;
    }

    /* Case B: multi-predecessor block (diamond/switch merge or loop header).
     * Bounded backward BFS from all reachable preds of b, stopping ONLY at idom(b).
     * Every visited block w != idom(b) (including b itself if reachable via a
     * backedge) can execute on some path from the end of idom(b) to entry of b. */
    enum { GVN_MEM_BFS_CAP = 24u };
    PirBlockId worklist[GVN_MEM_BFS_CAP];
    uint32_t wl_head = 0u;
    uint32_t wl_len  = 0u;
    for (uint32_t pi = 0u; pi < preds->len; ++pi) {
        PirBlockId p = preds->data[pi];
        if (p >= ctx->cfg->num_blocks || !ctx->cfg->reachable[p] || p == idom) {
            continue;
        }
        bool seen = false;
        for (uint32_t k = 0u; k < wl_len; ++k) {
            if (worklist[k] == p) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        if (wl_len >= GVN_MEM_BFS_CAP || ctx->blk_has_mem_barrier[p]) {
            gvn_mem_clear_all(ctx);
            return;
        }
        worklist[wl_len++] = p;
    }
    while (wl_head < wl_len) {
        PirBlockId w = worklist[wl_head++];
        const PirBlockIdVec *wpreds = &ctx->cfg->preds[w];
        for (uint32_t pi = 0u; pi < wpreds->len; ++pi) {
            PirBlockId pp = wpreds->data[pi];
            if (pp >= ctx->cfg->num_blocks || !ctx->cfg->reachable[pp] || pp == idom) {
                continue;
            }
            bool seen = false;
            for (uint32_t k = 0u; k < wl_len; ++k) {
                if (worklist[k] == pp) {
                    seen = true;
                    break;
                }
            }
            if (seen) continue;
            if (wl_len >= GVN_MEM_BFS_CAP || ctx->blk_has_mem_barrier[pp]) {
                gvn_mem_clear_all(ctx);
                return;
            }
            worklist[wl_len++] = pp;
        }
    }

    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    for (uint32_t wi = 0u; wi < wl_len &&
         (ctx->mem_loads.len > 0u || ctx->mem_stores.len > 0u); ++wi) {
        PirBlockId w = worklist[wi];
        uint32_t soff = ctx->blk_store_off[w];
        uint32_t scnt = ctx->blk_store_cnt[w];
        for (uint32_t si = 0u; si < scnt &&
             (ctx->mem_loads.len > 0u || ctx->mem_stores.len > 0u); ++si) {
            PirInstId st_iid = ctx->blk_store_iids.data[soff + si];
            const PirInst *st = &ctx->fn->insts.data[st_iid];
            if (st->op != PIR_OP_STORE || st->operand_count < 2u) {
                gvn_mem_clear_all(ctx);
                return;
            }
            uint32_t ssz = pir_type_bits(st->ty, ptr_bytes) / 8u;
            if (ssz == 0u) {
                gvn_mem_clear_all(ctx);
                return;
            }
            PirOperand st_ptr = st->operands[1];
            if (st_ptr.kind == PIR_OPER_VAL && st_ptr.u.val < ctx->nvals) {
                st_ptr.u.val = resolve_alias(ctx, st_ptr.u.val);
            }
            PirPtrInfo st_pi = pir_alias_decompose(ctx->fn, st_ptr, ptr_bytes);
            gvn_mem_kill_clobbered(ctx, st_ptr, &st_pi, ssz, st->tbaa);
        }
    }
}

/* =========================================================================
 * Diamond-Join Store-to-Load Forwarding (Load PRE -> SSA Block Parameter)
 * ========================================================================= */

static bool gvn_ptrs_disjoint_path_free(const GvnCtx *ctx,
                                        PirOperand p1, const PirPtrInfo *pi1, uint32_t sz1,
                                        PirOperand p2, const PirPtrInfo *pi2, uint32_t sz2) {
    if (!ctx->target || sz1 == 0u || sz2 == 0u) return false;
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    if (pir_alias_query_cached(ctx->mod, p1, pi1, sz1, p2, pi2, sz2, ptr_bytes) == PIR_ALIAS_NO) {
        return true;
    }
    if (ctx->non_cap) {
        if (pi1->kind == PIR_PTR_ALLOCA && pi1->obj_id < ctx->non_cap_cap &&
            ctx->non_cap[pi1->obj_id] &&
            !(pi2->kind == PIR_PTR_ALLOCA && pi2->obj_id == pi1->obj_id) &&
            gvn_ptr_unknown_not_truncated(ctx->fn, pi2)) {
            return true;
        }
        if (pi2->kind == PIR_PTR_ALLOCA && pi2->obj_id < ctx->non_cap_cap &&
            ctx->non_cap[pi2->obj_id] &&
            !(pi1->kind == PIR_PTR_ALLOCA && pi1->obj_id == pi2->obj_id) &&
            gvn_ptr_unknown_not_truncated(ctx->fn, pi1)) {
            return true;
        }
    }
    return false;
}

static bool gvn_diamond_validate_arg(GvnCtx *ctx, PirBlockId pred_blk, PirType load_ty,
                                     PirValueId avoid_val, PirOperand *arg_io) {
    PirOperand op = *arg_io;
    pir_op_strip_call_meta(&op);
    switch (op.kind) {
        case PIR_OPER_VAL: {
            PirValueId v = resolve_alias(ctx, op.u.val);
            if (v == PIR_INVALID_ID || v == avoid_val || v >= ctx->fn->values.len) return false;
            if (!pir_type_eq(ctx->fn->values.data[v].type, load_ty)) return false;
            PirBlockId db = ctx->fn->values.data[v].def_block;
            if (db >= ctx->cfg->num_blocks || !pir_dom_dominates(ctx->dom, db, pred_blk)) {
                return false;
            }
            op.u.val = v;
            op.type  = load_ty;
            *arg_io  = op;
            return true;
        }
        case PIR_OPER_IMM_INT:
            if (load_ty.kind != PIR_TYPE_SCALAR) return false;
            if (load_ty.u.scalar == PIR_SCALAR_PTR) {
                if (op.u.imm_int.lo != 0u || op.u.imm_int.hi != 0u || op.u.imm_int.is_negative) {
                    return false;
                }
            } else if (!pir_scalar_is_int(load_ty.u.scalar)) {
                return false;
            }
            op.type = load_ty;
            *arg_io = op;
            return true;
        case PIR_OPER_IMM_FLOAT:
            if (load_ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_float(load_ty.u.scalar)) {
                return false;
            }
            if (load_ty.u.scalar == PIR_SCALAR_F32 && op.u.imm_float.f32_overflow) return false;
            op.type = load_ty;
            *arg_io = op;
            return true;
        case PIR_OPER_SYM: {
            if (load_ty.kind != PIR_TYPE_SCALAR || load_ty.u.scalar != PIR_SCALAR_PTR) {
                return false;
            }
            uint16_t sym_as = op.u.sym.is_func ? 0u : pir_mod_global_addrspace(ctx->mod, &op);
            if (sym_as != load_ty.addrspace) return false;
            op.has_explicit_type = false;
            op.type = load_ty;
            *arg_io = op;
            return true;
        }
        case PIR_OPER_UNDEF:
            if (load_ty.kind != PIR_TYPE_SCALAR && load_ty.kind != PIR_TYPE_VECTOR) return false;
            op.type = load_ty;
            *arg_io = op;
            return true;
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            return false;
    }
    return false;
}

static bool gvn_diamond_lookup_idom_state(GvnCtx *ctx, PirBlockId pred_blk,
                                          PirOperand load_ptr, const PirPtrInfo *lpi,
                                          PirType load_ty, uint32_t lsz, uint32_t load_align,
                                          PirValueId avoid_val,
                                          uint32_t ml_beg, uint32_t ml_end,
                                          uint32_t ms_beg, uint32_t ms_end,
                                          PirOperand *out_val) {
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    for (uint32_t ui = ms_end; ui > ms_beg; --ui) {
        const GvnMemStoreUndo *u = &ctx->mem_store_undo.data[ui - 1u];
        if (u->idx >= u->prev_len) continue;
        const GvnActiveStore *as_e = &u->prev;
        if (as_e->size == lsz && pir_type_eq(as_e->ty, load_ty) &&
            pir_type_eq(as_e->ptr.type, load_ptr.type) &&
            gvn_align_compatible(as_e->align, load_align) &&
            (pir_operand_eq_exact(as_e->ptr, load_ptr) ||
             pir_alias_query_cached(ctx->mod, as_e->ptr, &as_e->ptr_info, as_e->size,
                                    load_ptr, lpi, lsz, ptr_bytes) == PIR_ALIAS_MUST)) {
            PirOperand cand = as_e->val;
            if (gvn_diamond_validate_arg(ctx, pred_blk, load_ty, avoid_val, &cand)) {
                *out_val = cand;
                return true;
            }
            return false;
        }
    }
    for (uint32_t ui = ml_end; ui > ml_beg; --ui) {
        const GvnMemLoadUndo *u = &ctx->mem_load_undo.data[ui - 1u];
        if (u->idx >= u->prev_len) continue;
        const GvnActiveLoad *al_e = &u->prev;
        if (al_e->size == lsz && pir_type_eq(al_e->ty, load_ty) &&
            pir_type_eq(al_e->ptr.type, load_ptr.type) &&
            gvn_align_compatible(al_e->align, load_align) &&
            (pir_operand_eq_exact(al_e->ptr, load_ptr) ||
             pir_alias_query_cached(ctx->mod, al_e->ptr, &al_e->ptr_info, al_e->size,
                                    load_ptr, lpi, lsz, ptr_bytes) == PIR_ALIAS_MUST)) {
            PirOperand cand = pir_op_val(al_e->val, load_ty);
            if (gvn_diamond_validate_arg(ctx, pred_blk, load_ty, avoid_val, &cand)) {
                *out_val = cand;
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool gvn_diamond_find_pred_val_rec(GvnCtx *ctx, PirBlockId join_blk,
                                          PirBlockId orig_pred_blk,
                                          PirBlockId start_blk, PirBlockId idom_join,
                                          PirOperand load_ptr, const PirPtrInfo *lpi,
                                          PirType load_ty, uint32_t lsz, uint32_t load_align,
                                          uint8_t load_tbaa,
                                          PirValueId avoid_val,
                                          uint32_t ml_beg, uint32_t ml_end,
                                          uint32_t ms_beg, uint32_t ms_end,
                                          uint32_t merge_depth, uint32_t *budget_io,
                                          PirOperand *out_val) {
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    PirBlockId cur = start_blk;
    PirBlockId visited[6];
    uint32_t nvis = 0u;

    for (uint32_t hop = 0u; hop < 6u; ++hop) {
        if (cur >= ctx->fn->blocks.len || cur == join_blk) return false;
        for (uint32_t vi = 0u; vi < nvis; ++vi) {
            if (visited[vi] == cur) return false;
        }
        visited[nvis++] = cur;

        /* If we reached idom(J), idom(J)'s saved exit memory state already reflects
         * all dominating loads/stores (including neutralized Load-PRE block params). */
        if (cur == idom_join &&
            gvn_diamond_lookup_idom_state(ctx, orig_pred_blk, load_ptr, lpi, load_ty, lsz,
                                          load_align, avoid_val, ml_beg, ml_end, ms_beg, ms_end,
                                          out_val)) {
            return true;
        }

        const PirBlock *blk = &ctx->fn->blocks.data[cur];
        for (uint32_t idx = blk->insts.len; idx > 0u; --idx) {
            if (*budget_io == 0u) return false;
            (*budget_io)--;
            const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[idx - 1u]];
            if (pir_inst_is_dbg(ins)) continue;
            uint32_t meff = pir_inst_effects(ctx->mod, ctx->fn, ins);

            if (ins->op == PIR_OP_STORE) {
                if ((meff & PIR_EFF_MEM_BARRIER) != 0u || ins->operand_count < 2u) return false;
                uint32_t ssz = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                if (ssz == 0u) return false;
                PirOperand st_ptr = ins->operands[1];
                if (st_ptr.kind == PIR_OPER_VAL && st_ptr.u.val < ctx->nvals) {
                    st_ptr.u.val = resolve_alias(ctx, st_ptr.u.val);
                }
                PirPtrInfo st_pi = pir_alias_decompose(ctx->fn, st_ptr, ptr_bytes);
                if (ins->flags == PIR_FLAG_NONE && ssz == lsz &&
                    pir_type_eq(ins->ty, load_ty) &&
                    pir_type_eq(st_ptr.type, load_ptr.type) &&
                    gvn_align_compatible(ins->align, load_align) &&
                    (pir_operand_eq_exact(st_ptr, load_ptr) ||
                     pir_alias_query_cached(ctx->mod, st_ptr, &st_pi, ssz,
                                            load_ptr, lpi, lsz, ptr_bytes) == PIR_ALIAS_MUST)) {
                    PirOperand cand = ins->operands[0];
                    if (gvn_diamond_validate_arg(ctx, orig_pred_blk, load_ty, avoid_val, &cand)) {
                        *out_val = cand;
                        return true;
                    }
                    return false;
                }
                if (!gvn_tbaa_disjoint(st_ptr, &st_pi, ssz, ins->tbaa,
                                       load_ptr, lpi, lsz, load_tbaa) &&
                    !gvn_ptrs_disjoint_path_free(ctx, st_ptr, &st_pi, ssz, load_ptr, lpi, lsz)) {
                    return false;
                }
            } else if (ins->op == PIR_OP_LOAD) {
                if ((meff & PIR_EFF_MEM_BARRIER) != 0u) return false;
                if (ins->flags == PIR_FLAG_NONE && (meff & PIR_EFF_MAY_TRAP) == 0u &&
                    ins->operand_count >= 1u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID) {
                    uint32_t ps = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                    if (ps == lsz && pir_type_eq(ins->ty, load_ty)) {
                        PirOperand p_ptr = ins->operands[0];
                        if (p_ptr.kind == PIR_OPER_VAL && p_ptr.u.val < ctx->nvals) {
                            p_ptr.u.val = resolve_alias(ctx, p_ptr.u.val);
                        }
                        if (pir_type_eq(p_ptr.type, load_ptr.type) &&
                            gvn_align_compatible(ins->align, load_align)) {
                            PirPtrInfo p_pi = pir_alias_decompose(ctx->fn, p_ptr, ptr_bytes);
                            if (pir_operand_eq_exact(p_ptr, load_ptr) ||
                                pir_alias_query_cached(ctx->mod, p_ptr, &p_pi, ps,
                                                       load_ptr, lpi, lsz, ptr_bytes) == PIR_ALIAS_MUST) {
                                PirOperand cand = pir_op_val(ins->results[0], load_ty);
                                if (gvn_diamond_validate_arg(ctx, orig_pred_blk, load_ty,
                                                             avoid_val, &cand)) {
                                    *out_val = cand;
                                    return true;
                                }
                                return false;
                            }
                        }
                    }
                }
            } else if ((meff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                return false;
            }
        }

        /* Step up toward idom(J) through single-pred chains OR up to 2 levels of
         * non-clobbering 2-pred sub-diamond merges. */
        if (cur == idom_join) return false;
        const PirBlockIdVec *cpreds = &ctx->cfg->preds[cur];
        PirBlockId rpreds[2];
        uint32_t rcnt = 0u;
        for (uint32_t pi = 0u; pi < cpreds->len; ++pi) {
            PirBlockId cp = cpreds->data[pi];
            if (cp >= ctx->cfg->num_blocks || !ctx->cfg->reachable[cp]) continue;
            if (rcnt < 2u) rpreds[rcnt] = cp;
            rcnt++;
        }
        if (rcnt == 1u) {
            PirBlockId next = rpreds[0];
            if (next != ctx->dom->idom[cur]) return false;
            cur = next;
            continue;
        }
        if (rcnt == 2u && merge_depth < 2u && rpreds[0] != rpreds[1] &&
            rpreds[0] != join_blk && rpreds[1] != join_blk &&
            !pir_dom_dominates(ctx->dom, cur, rpreds[0]) &&
            !pir_dom_dominates(ctx->dom, cur, rpreds[1]) &&
            pir_dom_dominates(ctx->dom, idom_join, rpreds[0]) &&
            pir_dom_dominates(ctx->dom, idom_join, rpreds[1])) {
            PirOperand sub0, sub1;
            if (gvn_diamond_find_pred_val_rec(ctx, join_blk, orig_pred_blk, rpreds[0], idom_join,
                                              load_ptr, lpi, load_ty, lsz, load_align, load_tbaa,
                                              avoid_val, ml_beg, ml_end, ms_beg, ms_end,
                                              merge_depth + 1u, budget_io, &sub0) &&
                gvn_diamond_find_pred_val_rec(ctx, join_blk, orig_pred_blk, rpreds[1], idom_join,
                                              load_ptr, lpi, load_ty, lsz, load_align, load_tbaa,
                                              avoid_val, ml_beg, ml_end, ms_beg, ms_end,
                                              merge_depth + 1u, budget_io, &sub1) &&
                pir_operand_eq_exact(sub0, sub1) &&
                gvn_diamond_validate_arg(ctx, orig_pred_blk, load_ty, avoid_val, &sub0)) {
                *out_val = sub0;
                return true;
            }
        }
        return false;
    }
    return false;
}

static bool gvn_diamond_find_pred_val(GvnCtx *ctx, PirBlockId join_blk,
                                      PirBlockId pred_blk, PirBlockId idom_join,
                                      PirOperand load_ptr, const PirPtrInfo *lpi,
                                      PirType load_ty, uint32_t lsz, uint32_t load_align,
                                      uint8_t load_tbaa,
                                      PirValueId avoid_val,
                                      uint32_t ml_beg, uint32_t ml_end,
                                      uint32_t ms_beg, uint32_t ms_end,
                                      PirOperand *out_val) {
    uint32_t budget = 96u;
    return gvn_diamond_find_pred_val_rec(ctx, join_blk, pred_blk, pred_blk, idom_join,
                                         load_ptr, lpi, load_ty, lsz, load_align, load_tbaa,
                                         avoid_val, ml_beg, ml_end, ms_beg, ms_end,
                                         0u, &budget, out_val);
}

static bool gvn_diamond_pred_term_ok(const PirFunction *fn, PirBlockId pred_blk,
                                     PirBlockId join_blk, uint32_t expect_argc) {
    const PirBlock *pblk = &fn->blocks.data[pred_blk];
    if (pblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    if (term->op != PIR_OP_JMP && term->op != PIR_OP_BR && term->op != PIR_OP_SWITCH) {
        return false;
    }
    uint32_t nt = pir_inst_target_count(term);
    uint32_t hits = 0u;
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        const PirBranchTarget *bt = pir_inst_target_const(term, ti);
        if (bt->target == join_blk) {
            if (bt->arg_count != expect_argc) return false;
            hits++;
        }
    }
    return hits > 0u;
}

static void gvn_diamond_append_edge_arg(GvnCtx *ctx, PirBlockId pred_blk,
                                        PirBlockId join_blk, PirOperand arg) {
    const PirBlock *pblk = &ctx->fn->blocks.data[pred_blk];
    PirInst *term = &ctx->fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        PirBranchTarget *bt = pir_inst_target(term, ti);
        if (bt->target != join_blk) continue;
        uint32_t oc = bt->arg_count;
        PirOperand *na = pir_alloc_ops(ctx->mod, oc + 1u);
        for (uint32_t k = 0u; k < oc; ++k) na[k] = bt->args[k];
        na[oc]        = arg;
        bt->args      = na;
        bt->arg_count = oc + 1u;
        if (ctx->use_counts && arg.kind == PIR_OPER_VAL && arg.u.val < ctx->nvals) {
            ctx->use_counts[arg.u.val]++;
        }
    }
}

static bool gvn_try_diamond_load_pre(GvnCtx *ctx, PirBlockId b, uint32_t j, PirInstId iid,
                                     const PirPtrInfo *lpi, uint32_t lsz,
                                     uint32_t ml_beg, uint32_t ml_end,
                                     uint32_t ms_beg, uint32_t ms_end,
                                     uint32_t *j_pre_params_io) {
    if (b == 0u || b >= ctx->cfg->num_blocks || j > 64u) return false;
    uint32_t max_params = pir_target_is_tight_regs(ctx->target) ? 2u : 6u;
    if (*j_pre_params_io >= max_params || ctx->fn->blocks.data[b].params.len >= 32u) return false;

    const PirBlockIdVec *preds = &ctx->cfg->preds[b];
    if (preds->len != 2u) return false;
    PirBlockId p0 = preds->data[0];
    PirBlockId p1 = preds->data[1];
    if (p0 == p1 || p0 >= ctx->cfg->num_blocks || p1 >= ctx->cfg->num_blocks ||
        !ctx->cfg->reachable[p0] || !ctx->cfg->reachable[p1]) {
        return false;
    }
    /* Skip loop headers (backedges may rebind block-parameter pointer bases). */
    if (pir_dom_dominates(ctx->dom, b, p0) || pir_dom_dominates(ctx->dom, b, p1)) return false;

    PirBlockId idom_j = ctx->dom->idom[b];
    if (idom_j == PIR_INVALID_ID || idom_j >= ctx->cfg->num_blocks) return false;

    uint32_t old_pcnt = ctx->fn->blocks.data[b].params.len;
    if (!gvn_diamond_pred_term_ok(ctx->fn, p0, b, old_pcnt) ||
        !gvn_diamond_pred_term_ok(ctx->fn, p1, b, old_pcnt)) {
        return false;
    }

    PirInst *ins = &ctx->fn->insts.data[iid];
    PirOperand load_ptr = ins->operands[0];
    PirType load_ty     = ins->ty;
    uint32_t load_align = ins->align;
    uint8_t load_tbaa   = ins->tbaa;
    PirValueId old_res  = ins->results[0];
    uint8_t ptr_bytes   = ctx->target->ptr_bytes;

    /* Ensure no aliasing store or barrier occurred earlier in join block b. */
    bool prefix_no_trap = true;
    const PirBlock *jblk = &ctx->fn->blocks.data[b];
    for (uint32_t k = 0u; k < j; ++k) {
        const PirInst *prev = &ctx->fn->insts.data[jblk->insts.data[k]];
        if (pir_inst_is_dbg(prev)) continue;
        uint32_t peff = pir_inst_effects(ctx->mod, ctx->fn, prev);
        if ((peff & PIR_EFF_MAY_TRAP) != 0u) prefix_no_trap = false;
        if (prev->op == PIR_OP_STORE) {
            if ((peff & PIR_EFF_MEM_BARRIER) != 0u || prev->operand_count < 2u) return false;
            uint32_t psz = pir_type_bits(prev->ty, ptr_bytes) / 8u;
            if (psz == 0u) return false;
            PirPtrInfo p_pi = pir_alias_decompose(ctx->fn, prev->operands[1], ptr_bytes);
            if (!gvn_tbaa_disjoint(prev->operands[1], &p_pi, psz, prev->tbaa,
                                   load_ptr, lpi, lsz, load_tbaa) &&
                !gvn_ptrs_disjoint_path_free(ctx, prev->operands[1], &p_pi, psz,
                                             load_ptr, lpi, lsz)) {
                return false;
            }
        } else if (prev->op == PIR_OP_LOAD) {
            if ((peff & PIR_EFF_MEM_BARRIER) != 0u) return false;
        } else if ((peff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
            return false;
        }
    }

    PirOperand val0, val1;
    bool ok0 = gvn_diamond_find_pred_val(ctx, b, p0, idom_j, load_ptr, lpi, load_ty, lsz, load_align,
                                         load_tbaa, old_res, ml_beg, ml_end, ms_beg, ms_end, &val0);
    bool ok1 = gvn_diamond_find_pred_val(ctx, b, p1, idom_j, load_ptr, lpi, load_ty, lsz, load_align,
                                         load_tbaa, old_res, ml_beg, ml_end, ms_beg, ms_end, &val1);
    if (!ok0 && !ok1) {
        return false;
    }

    /* Single-sided Cold-Call / Clobber Diamond Load-PRE:
     * When one arm already has the loaded value available (hot path) and the other arm
     * clobbered memory (e.g. cold refill call) and unconditionally jumps to `b`, insert
     * the reload ONLY at the end of the clobbered arm when proven non-trapping/safe
     * and feed both arms into a block-param PHI at `b`. */
    if (ok0 != ok1) {
        if (!prefix_no_trap || !ctx->blk_has_mem_barrier) return false;
        PirBlockId miss_p = ok0 ? p1 : p0;
        if (miss_p == idom_j || miss_p >= ctx->fn->blocks.len) return false;
        if (!ctx->blk_has_mem_barrier[miss_p] && ctx->blk_store_cnt[miss_p] == 0u) return false;
        PirBlock *mblk = &ctx->fn->blocks.data[miss_p];
        if (mblk->insts.len == 0u) return false;
        const PirInst *mterm = &ctx->fn->insts.data[mblk->insts.data[mblk->insts.len - 1u]];
        if (mterm->op != PIR_OP_JMP || mterm->targets[0].target != b) return false;

        /* Verify load_ptr dominates miss_p (and is not defined inside join block b). */
        if (load_ptr.kind == PIR_OPER_VAL) {
            if (load_ptr.u.val >= ctx->fn->values.len) return false;
            PirBlockId pdb = ctx->fn->values.data[load_ptr.u.val].def_block;
            if (pdb >= ctx->cfg->num_blocks || pdb == b ||
                !pir_dom_dominates(ctx->dom, pdb, miss_p)) {
                return false;
            }
        } else if (load_ptr.kind != PIR_OPER_SYM) {
            return false;
        }

        /* Require explicit safety proof: pointer was already loaded/stored on the dominating
         * path, OR is an alloca/global/proven-nonnull pointer. */
        PirOperand dom_probe;
        bool proven_safe =
            gvn_diamond_lookup_idom_state(ctx, miss_p, load_ptr, lpi, load_ty, lsz,
                                          load_align, old_res, ml_beg, ml_end, ms_beg, ms_end,
                                          &dom_probe) ||
            lpi->kind == PIR_PTR_ALLOCA || lpi->kind == PIR_PTR_GLOBAL ||
            (load_ptr.kind == PIR_OPER_VAL && load_ptr.u.val < ctx->nvals &&
             ctx->nonnull && ctx->nonnull[load_ptr.u.val]);
        if (!proven_safe) return false;

        PirOperand clean_ptr = load_ptr;
        pir_op_strip_call_meta(&clean_ptr);
        PirInst new_ld = pir_make_inst(PIR_OP_LOAD, load_ty, ins->src_line, ins->loc_idx);
        new_ld.align         = load_align;
        new_ld.tbaa          = load_tbaa;
        new_ld.flags         = PIR_FLAG_NONE;
        new_ld.operand_count = 1u;
        new_ld.operands      = pir_alloc_ops(ctx->mod, 1u);
        new_ld.operands[0]   = clean_ptr;
        PirInstId new_iid    = ctx->fn->insts.len;
        PirValueId pre_v     = pir_fn_new_val(ctx->mod, ctx->fn, "lpre_ld", load_ty,
                                              miss_p, new_iid, 0u);
        new_ld.results[0]    = pre_v;
        PIR_VEC_PUSH(&ctx->fn->insts, new_ld);
        gvn_grow_vals(ctx);
        if (ctx->use_counts && clean_ptr.kind == PIR_OPER_VAL && clean_ptr.u.val < ctx->nvals) {
            ctx->use_counts[clean_ptr.u.val]++;
        }
        mblk = &ctx->fn->blocks.data[miss_p];
        PirInstId term_iid = mblk->insts.data[mblk->insts.len - 1u];
        mblk->insts.data[mblk->insts.len - 1u] = new_iid;
        PIR_VEC_PUSH(&mblk->insts, term_iid);

        ins = &ctx->fn->insts.data[iid];
        if (!ok0) val0 = pir_op_val(pre_v, load_ty);
        else      val1 = pir_op_val(pre_v, load_ty);
    }

    /* Fast path: both predecessors produce the exact same value dominating J. */
    if (pir_operand_eq_exact(val0, val1) &&
        (val0.kind != PIR_OPER_VAL ||
         pir_dom_dominates(ctx->dom, ctx->fn->values.data[val0.u.val].def_block, b))) {
        if (val0.kind == PIR_OPER_VAL) {
            PirValueId sv = val0.u.val;
            gvn_set_alias(ctx, old_res, sv);
            ins->op            = PIR_OP_COPY;
            ins->flags         = PIR_FLAG_NONE;
            ins->align         = 0u;
            ins->imm_u64       = 0u;
            ins->operands      = pir_alloc_ops(ctx->mod, 1u);
            ins->operands[0]   = pir_op_val(sv, load_ty);
            ins->operand_count = 1u;
            if (ctx->mem_loads.len < 64u) {
                GvnActiveLoad al_e;
                al_e.ptr      = load_ptr;
                al_e.ptr_info = *lpi;
                al_e.val      = sv;
                al_e.ty       = load_ty;
                al_e.size     = lsz;
                al_e.align    = load_align;
                al_e.tbaa     = load_tbaa;
                gvn_mem_load_push(ctx, al_e);
            }
        } else {
            pir_init_materialize_inst(ctx->mod, ins, load_ty, val0);
            if (ins->op == PIR_OP_CONST && old_res < ctx->nvals) {
                if (ins->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_scalar_int_bits(load_ty) > 0u) {
                    uint64_t cv = ins->operands[0].u.imm_int.is_negative
                        ? (UINT64_C(0) - ins->operands[0].u.imm_int.lo)
                        : ins->operands[0].u.imm_int.lo;
                    ctx->consts[old_res].is_int = true;
                    ctx->consts[old_res].bits   = cv;
                } else if (ins->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                           load_ty.kind == PIR_TYPE_SCALAR &&
                           (load_ty.u.scalar == PIR_SCALAR_F32 ||
                            load_ty.u.scalar == PIR_SCALAR_F64)) {
                    PirOperand fop = ins->operands[0];
                    fop.type = load_ty;
                    ctx->consts[old_res].is_float = true;
                    ctx->consts[old_res].fbits    = pir_imm_float_bits(&fop);
                }
            }
            if (ctx->mem_loads.len < 64u) {
                GvnActiveLoad al_e;
                al_e.ptr      = load_ptr;
                al_e.ptr_info = *lpi;
                al_e.val      = old_res;
                al_e.ty       = load_ty;
                al_e.size     = lsz;
                al_e.align    = load_align;
                al_e.tbaa     = load_tbaa;
                gvn_mem_load_push(ctx, al_e);
            }
        }
        ctx->changed = true;
        return true;
    }

    /* Insert a new SSA block parameter on join block b and pass val0/val1 on edges. */
    PirValueId pv = pir_fn_new_val(ctx->mod, ctx->fn, "lpre", load_ty, b, PIR_INVALID_ID, old_pcnt);
    gvn_grow_vals(ctx);
    PIR_VEC_PUSH(&ctx->fn->blocks.data[b].params, pv);
    gvn_diamond_append_edge_arg(ctx, p0, b, val0);
    gvn_diamond_append_edge_arg(ctx, p1, b, val1);

    ins = &ctx->fn->insts.data[iid];
    gvn_set_alias(ctx, old_res, pv);
    ins->op            = PIR_OP_COPY;
    ins->flags         = PIR_FLAG_NONE;
    ins->align         = 0u;
    ins->imm_u64       = 0u;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = pir_op_val(pv, load_ty);
    ins->operand_count = 1u;

    if (ctx->mem_loads.len < 64u) {
        GvnActiveLoad al_e;
        al_e.ptr      = load_ptr;
        al_e.ptr_info = *lpi;
        al_e.val      = pv;
        al_e.ty       = load_ty;
        al_e.size     = lsz;
        al_e.align    = load_align;
        al_e.tbaa     = load_tbaa;
        gvn_mem_load_push(ctx, al_e);
    }
    (*j_pre_params_io)++;
    ctx->changed = true;
    return true;
}

/* =========================================================================
 * Cross-Target Lightweight String Builtin Lowering (16/32/64-bit)
 * ========================================================================= */

static PirType gvn_c_int_type(const PirTargetSpec *target) {
    return (target && target->ptr_bytes == 2u)
           ? pir_type_scalar(PIR_SCALAR_I16)
           : pir_type_scalar(PIR_SCALAR_I32);
}

static bool gvn_str_ptr_is_as0(const GvnCtx *ctx, PirOperand op) {
    PirType pty = pir_lower_resolve_ptr_type(ctx->mod, ctx->fn, op);
    return pty.kind == PIR_TYPE_SCALAR && pty.u.scalar == PIR_SCALAR_PTR && pty.addrspace == 0u;
}

static bool gvn_str_ptr_proven_bytes(const GvnCtx *ctx, PirOperand ptr_op, uint64_t need_bytes) {
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    PirPtrInfo pi = pir_alias_decompose(ctx->fn, ptr_op, ptr_bytes);
    if (!pi.has_offset || pi.offset < 0) return false;
    uint64_t uoff = (uint64_t)pi.offset;
    if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id < ctx->fn->insts.len) {
        const PirInst *ai = &ctx->fn->insts.data[pi.obj_id];
        return ai->op == PIR_OP_ALLOCA_PTR && ai->imm_u64 >= need_bytes &&
               uoff <= ai->imm_u64 - need_bytes;
    }
    if (pi.kind == PIR_PTR_GLOBAL && pi.global_name) {
        uint32_t gid = pir_mod_find_global_by_name(ctx->mod, pi.global_name, pi.obj_id, NULL);
        if (gid != PIR_INVALID_ID && gid < ctx->mod->globals.len) {
            const PirGlobal *g = &ctx->mod->globals.data[gid];
            if (g->linkage != PIR_LINK_EXTERN && g->addrspace == 0u) {
                uint64_t gsz = pir_global_byte_size(g, ptr_bytes);
                return gsz >= need_bytes && uoff <= gsz - need_bytes;
            }
        }
    }
    return false;
}

static uint32_t gvn_str_ptr_proven_align(const GvnCtx *ctx, PirOperand ptr_op) {
    uint8_t ptr_bytes = ctx->target->ptr_bytes;
    PirPtrInfo pi = pir_alias_decompose(ctx->fn, ptr_op, ptr_bytes);
    uint32_t base_al = 0u;
    if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id < ctx->fn->insts.len) {
        base_al = ctx->fn->insts.data[pi.obj_id].align;
    } else if (pi.kind == PIR_PTR_GLOBAL && pi.global_name) {
        uint32_t gid = pir_mod_find_global_by_name(ctx->mod, pi.global_name, pi.obj_id, NULL);
        if (gid != PIR_INVALID_ID && gid < ctx->mod->globals.len) {
            base_al = ctx->mod->globals.data[gid].align;
        }
    }
    if (base_al <= 1u || (base_al & (base_al - 1u)) != 0u) return 1u;
    if (!pi.has_offset) {
        if (pi.stride <= 1u) return 1u;
        uint64_t lsb = pi.stride & (UINT64_C(0) - pi.stride);
        return (lsb < (uint64_t)base_al) ? (uint32_t)lsb : base_al;
    }
    if (pi.offset == 0) return base_al;
    uint64_t off_u = (uint64_t)pi.offset;
    uint64_t lsb = off_u & (UINT64_C(0) - off_u);
    return (lsb < (uint64_t)base_al) ? (uint32_t)lsb : base_al;
}

/* Find the unique same-block cmp_eq/cmp_ne against zero/null consuming res_v. */
static bool gvn_find_single_zero_cmp_use(GvnCtx *ctx, PirBlockId b, uint32_t call_pos,
                                         PirValueId res_v, bool is_ptr_cmp,
                                         PirInstId *out_cmp_iid) {
    if (ctx->has_dbg || !ctx->use_counts || res_v == PIR_INVALID_ID ||
        res_v >= ctx->nvals || ctx->use_counts[res_v] != 1u) {
        return false;
    }
    const PirBlock *blk = &ctx->fn->blocks.data[b];
    uint32_t limit = blk->insts.len;
    if (limit > call_pos + 65u) limit = call_pos + 65u;
    for (uint32_t k = call_pos + 1u; k < limit; ++k) {
        PirInstId ciid = blk->insts.data[k];
        const PirInst *cins = &ctx->fn->insts.data[ciid];
        if (!pir_inst_uses_val(cins, res_v)) continue;
        if ((cins->op != PIR_OP_CMP_EQ && cins->op != PIR_OP_CMP_NE) ||
            cins->operand_count != 2u ||
            cins->results[0] == PIR_INVALID_ID || cins->results[1] != PIR_INVALID_ID) {
            return false;
        }
        bool u0 = (cins->operands[0].kind == PIR_OPER_VAL &&
                   resolve_alias(ctx, cins->operands[0].u.val) == res_v);
        bool u1 = (cins->operands[1].kind == PIR_OPER_VAL &&
                   resolve_alias(ctx, cins->operands[1].u.val) == res_v);
        if (u0 == u1) return false;
        PirOperand other = u0 ? cins->operands[1] : cins->operands[0];
        if (is_ptr_cmp) {
            if (cins->ty.kind != PIR_TYPE_SCALAR || cins->ty.u.scalar != PIR_SCALAR_PTR ||
                cins->ty.addrspace != 0u || !gvn_op_is_null_ptr(ctx, other)) {
                return false;
            }
        } else {
            uint32_t cbits = pir_scalar_int_bits(cins->ty);
            uint64_t kv = 0u;
            if (cbits == 0u ||
                (!get_int_const(ctx, other, cbits, &kv) && !pir_op_const_int(ctx->fn, other, &kv)) ||
                (kv & pir_mask_bits(cbits)) != 0u) {
                return false;
            }
        }
        *out_cmp_iid = ciid;
        return true;
    }
    return false;
}

static PirFuncId gvn_find_existing_memcpy(const PirModule *mod, PirType ptr_ty, PirType idx_ty) {
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->name || strcmp(f->name, "memcpy") != 0) continue;
        if (f->is_defined || f->is_weak_extern || f->cc != PIR_CC_C || f->is_variadic ||
            f->cabi_ret.kind != PIR_CABI_RET_NONE ||
            (f->attrs & PIR_FATTR_RETURNS_TWICE) != 0u ||
            f->param_count != 3u || pir_fn_ret_count(f) != 1u ||
            !pir_type_eq(f->ret_type, ptr_ty)) {
            return PIR_INVALID_ID;
        }
        for (uint32_t k = 0u; k < 3u; ++k) {
            if (f->params[k].abi_kind != PIR_PARAM_NORMAL ||
                f->params[k].abi_byval_size != 0u ||
                f->params[k].abi_stack_align != 0u ||
                f->params[k].abi_force_stack ||
                f->params[k].abi_group_words != 0u) {
                return PIR_INVALID_ID;
            }
        }
        if (!pir_type_eq(f->params[0].type, ptr_ty) ||
            !pir_type_eq(f->params[1].type, ptr_ty) ||
            !pir_type_eq(f->params[2].type, idx_ty)) {
            return PIR_INVALID_ID;
        }
        return fi;
    }
    return PIR_INVALID_ID;
}

static PirValueId gvn_emit_load_i8_before(GvnCtx *ctx, PirBlockId b, uint32_t *j_io,
                                          PirOperand ptr_op, uint64_t off,
                                          uint32_t sline, uint32_t sloc, const char *pfx) {
    PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirOperand addr = ptr_op;
    if (off > 0u) {
        PirType idx_ty = pir_ptr_idx_type(ctx->target->ptr_bytes);
        PirValueId pv = pir_fn_new_val(ctx->mod, ctx->fn, "strp", ptr_ty, b, PIR_INVALID_ID, 0u);
        gvn_grow_vals(ctx);
        PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
        pa.operand_count = 2u;
        pa.operands      = pir_alloc_ops(ctx->mod, 2u);
        pa.operands[0]   = ptr_op;
        pa.operands[1]   = pir_op_imm_i(off, false, idx_ty);
        pa.results[0]    = pv;
        gvn_insert_inst_before(ctx, b, j_io, pa);
        addr = pir_op_val(pv, ptr_ty);
    }
    PirValueId lv = pir_fn_new_val(ctx->mod, ctx->fn, pfx, i8_ty, b, PIR_INVALID_ID, 0u);
    gvn_grow_vals(ctx);
    PirInst ld = pir_make_inst(PIR_OP_LOAD, i8_ty, sline, sloc);
    ld.align         = 1u;
    ld.operand_count = 1u;
    ld.operands      = pir_alloc_ops(ctx->mod, 1u);
    ld.operands[0]   = addr;
    ld.results[0]    = lv;
    gvn_insert_inst_before(ctx, b, j_io, ld);
    return lv;
}

static PirType gvn_chunk_int_type(uint32_t bytes) {
    if (bytes == 8u) return pir_type_scalar(PIR_SCALAR_I64);
    if (bytes == 4u) return pir_type_scalar(PIR_SCALAR_I32);
    if (bytes == 2u) return pir_type_scalar(PIR_SCALAR_I16);
    return pir_type_scalar(PIR_SCALAR_I8);
}

static bool gvn_try_lower_strcpy_const(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInstId iid,
                                       PirOperand dst_op, PirOperand src_op, uint64_t lit_len) {
    if (lit_len > 32u) return false;
    uint64_t copy_len = lit_len + 1u;
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_ptr_idx_type(ctx->target->ptr_bytes);

    /* Prefer inline constant stores for small copies when chunk count stays lean
     * (works even without an existing @memcpy declaration and avoids late libcalls). */
    uint8_t buf[33];
    if (dst_op.kind == PIR_OPER_VAL && gvn_read_rodata_bytes(ctx, src_op, buf, copy_len) &&
        buf[lit_len] == 0u) {
        uint32_t ptr_b = ctx->target->ptr_bytes;
        uint32_t max_int_b = (ctx->target->caps.max_int_bits > 0u)
                             ? ((uint32_t)ctx->target->caps.max_int_bits / 8u) : 8u;
        uint32_t max_word = (max_int_b < ptr_b) ? max_int_b : ptr_b;
        if (ctx->target->arch == PIR_ARCH_AVR) max_word = 1u;
        if (max_word > 8u) max_word = 8u;
        if (max_word == 0u) max_word = 1u;

        uint32_t dal = gvn_str_ptr_proven_align(ctx, dst_op);
        uint32_t eff_al = ctx->target->caps.has_fast_unaligned ? max_word : dal;
        if (eff_al > max_word) eff_al = max_word;
        if (eff_al == 0u) eff_al = 1u;

        uint64_t offs[8];
        uint32_t cszs[8];
        uint32_t nchunks = 0u;
        uint64_t off = 0u;
        bool fits_inline = true;
        while (off < copy_len) {
            if (nchunks >= 8u) { fits_inline = false; break; }
            uint64_t rem = copy_len - off;
            uint32_t csz = 1u;
            if (rem >= 8u && eff_al >= 8u) csz = 8u;
            else if (rem >= 4u && eff_al >= 4u) csz = 4u;
            else if (rem >= 2u && eff_al >= 2u) csz = 2u;
            offs[nchunks] = off;
            cszs[nchunks] = csz;
            nchunks++;
            off += csz;
        }
        if (fits_inline && nchunks > 0u) {
            uint32_t sline = ctx->fn->insts.data[iid].src_line;
            uint32_t sloc  = ctx->fn->insts.data[iid].loc_idx;
            bool has_res   = (ctx->fn->insts.data[iid].results[0] != PIR_INVALID_ID);
            bool is_be     = ctx->target->is_big_endian;
            uint32_t emit_before = has_res ? nchunks : (nchunks - 1u);

            for (uint32_t k = 0u; k < nchunks; ++k) {
                uint32_t csz = cszs[k];
                PirType cty = gvn_chunk_int_type(csz);
                uint32_t stal = (dal < csz) ? dal : csz;
                if (stal == 0u) stal = 1u;
                uint64_t packed = 0u;
                for (uint32_t bi = 0u; bi < csz; ++bi) {
                    uint32_t sh = is_be ? ((csz - 1u - bi) * 8u) : (bi * 8u);
                    packed |= ((uint64_t)buf[offs[k] + bi] << sh);
                }
                PirOperand addr = dst_op;
                if (offs[k] > 0u) {
                    PirValueId pv = pir_fn_new_val(ctx->mod, ctx->fn, "scpy_p", ptr_ty,
                                                   b, PIR_INVALID_ID, 0u);
                    gvn_grow_vals(ctx);
                    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                    pa.operand_count = 2u;
                    pa.operands      = pir_alloc_ops(ctx->mod, 2u);
                    pa.operands[0]   = dst_op;
                    pa.operands[1]   = pir_op_imm_i(offs[k], false, idx_ty);
                    pa.results[0]    = pv;
                    gvn_insert_inst_before(ctx, b, j_io, pa);
                    addr = pir_op_val(pv, ptr_ty);
                }
                if (k < emit_before) {
                    PirInst st = pir_make_inst(PIR_OP_STORE, cty, sline, sloc);
                    st.align         = stal;
                    st.operand_count = 2u;
                    st.operands      = pir_alloc_ops(ctx->mod, 2u);
                    st.operands[0]   = pir_op_imm_i(packed, false, cty);
                    st.operands[1]   = addr;
                    gvn_insert_inst_before(ctx, b, j_io, st);
                } else {
                    PirInst *ins = &ctx->fn->insts.data[iid];
                    ins->op            = PIR_OP_STORE;
                    ins->ty            = cty;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->align         = stal;
                    ins->imm_u64       = 0u;
                    ins->operand_count = 2u;
                    ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                    ins->operands[0]   = pir_op_imm_i(packed, false, cty);
                    ins->operands[1]   = addr;
                    if (ctx->use_counts && addr.kind == PIR_OPER_VAL && addr.u.val < ctx->nvals) {
                        ctx->use_counts[addr.u.val]++;
                    }
                }
            }
            if (has_res) {
                PirInst *ins = &ctx->fn->insts.data[iid];
                ins->op            = PIR_OP_COPY;
                ins->ty            = ptr_ty;
                ins->flags         = PIR_FLAG_NONE;
                ins->align         = 0u;
                ins->imm_u64       = 0u;
                ins->operand_count = 1u;
                ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                ins->operands[0]   = dst_op;
            }
            gvn_mem_clear_all(ctx);
            ctx->changed = true;
            return true;
        }
    }

    /* Fallback: replace strcpy(dst, @lit) -> memcpy(dst, @lit, L + 1) if @memcpy is declared. */
    PirFuncId mc_id = gvn_find_existing_memcpy(ctx->mod, ptr_ty, idx_ty);
    if (mc_id != PIR_INVALID_ID) {
        PirInst *ins = &ctx->fn->insts.data[iid];
        ins->operands      = pir_alloc_ops(ctx->mod, 4u);
        ins->operands[0]   = pir_op_sym_func(ctx->mod->funcs.data[mc_id].name, mc_id);
        ins->operands[1]   = dst_op;
        ins->operands[2]   = src_op;
        ins->operands[3]   = pir_op_imm_i(copy_len, false, idx_ty);
        ins->operand_count = 4u;
        ctx->changed       = true;
        return true;
    }
    return false;
}

static bool gvn_try_lower_strchr_null_cmp(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInstId iid,
                                          PirOperand lit_op, PirOperand ch_op, uint64_t lit_len) {
    if (lit_len > 32u) return false;
    PirInst *ins0 = &ctx->fn->insts.data[iid];
    PirValueId res_v = ins0->results[0];
    if (res_v == PIR_INVALID_ID) return false;

    PirInstId cmp_iid = PIR_INVALID_ID;
    if (!gvn_find_single_zero_cmp_use(ctx, b, *j_io, res_v, true, &cmp_iid)) return false;

    uint8_t lit[33];
    if (!gvn_read_rodata_bytes(ctx, lit_op, lit, lit_len + 1u) || lit[lit_len] != 0u) {
        return false;
    }

    PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType cint_ty = gvn_c_int_type(ctx->target);
    uint32_t cbits = pir_scalar_int_bits(cint_ty);
    uint32_t sline = ins0->src_line;
    uint32_t sloc  = ins0->loc_idx;

    /* Compile-time constant character fold (exact C (char)c semantics including NUL). */
    uint64_t cv = 0u;
    if (get_int_const(ctx, ch_op, cbits, &cv)) {
        uint8_t ch = (uint8_t)(cv & 0xFFu);
        bool found = (ch == 0u);
        for (uint64_t k = 0u; k < lit_len && !found; ++k) {
            if (lit[k] == ch) found = true;
        }
        PirInst *cins = &ctx->fn->insts.data[cmp_iid];
        uint64_t cres = (cins->op == PIR_OP_CMP_EQ) ? (found ? 0u : 1u) : (found ? 1u : 0u);
        rewrite_to_const_int(ctx, cins, cres, i8_ty);
        PirInst *ins = &ctx->fn->insts.data[iid];
        ins->op            = PIR_OP_CONST;
        ins->ty            = ptr_ty;
        ins->flags         = PIR_FLAG_NONE;
        ins->operand_count = 1u;
        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
        ins->operands[0]   = pir_op_imm_i(0u, false, ptr_ty);
        ctx->changed       = true;
        return true;
    }

    if (ch_op.kind != PIR_OPER_VAL) return false;

    uint32_t max_bits = (ctx->target->caps.max_int_bits > 0u)
                        ? (uint32_t)ctx->target->caps.max_int_bits : 64u;
    if (max_bits > 64u) max_bits = 64u;
    if (max_bits < 16u) return false;
    PirType w_ty = (max_bits >= 64u) ? pir_type_scalar(PIR_SCALAR_I64)
                 : (max_bits >= 32u) ? pir_type_scalar(PIR_SCALAR_I32)
                                     : pir_type_scalar(PIR_SCALAR_I16);
    uint32_t W = pir_scalar_int_bits(w_ty);

    uint8_t min_ch = 255u;
    uint8_t max_ch = 0u;
    for (uint64_t k = 0u; k < lit_len; ++k) {
        if (lit[k] == 0u) return false;
        if (lit[k] < min_ch) min_ch = lit[k];
        if (lit[k] > max_ch) max_ch = lit[k];
    }

    bool fit_zero_base = (lit_len == 0u) || ((uint32_t)max_ch < W);
    bool fit_shifted   = (lit_len > 0u) && ((uint32_t)(max_ch - min_ch) < W);
    if (!fit_zero_base && !fit_shifted) return false;

    PirValueId c8 = gvn_emit_un_before(ctx, b, j_io, PIR_OP_TRUNC, i8_ty, ch_op,
                                       sline, sloc, "sch_c8");
    if (lit_len == 0u) {
        /* strchr("", c) != NULL iff (char)c == '\0'. */
        PirInst *cins = &ctx->fn->insts.data[cmp_iid];
        cins->op          = (cins->op == PIR_OP_CMP_EQ) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
        cins->ty          = i8_ty;
        cins->flags       = PIR_FLAG_NONE;
        cins->operands[0] = pir_op_val(c8, i8_ty);
        cins->operands[1] = pir_op_imm_i(0u, false, i8_ty);
        if (ctx->use_counts && c8 < ctx->nvals) ctx->use_counts[c8]++;
    } else {
        PirValueId u = gvn_emit_un_before(ctx, b, j_io, PIR_OP_ZEXT, w_ty,
                                          pir_op_val(c8, i8_ty), sline, sloc, "sch_u");
        PirValueId matched;
        if (fit_zero_base) {
            uint64_t mask = UINT64_C(1); /* bit 0: strchr(@lit, '\0') is non-NULL */
            for (uint64_t k = 0u; k < lit_len; ++k) {
                mask |= (UINT64_C(1) << lit[k]);
            }
            PirValueId in_rng = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_CMP_LT_U, w_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(u, w_ty),
                                                    pir_op_imm_i((uint64_t)W, false, w_ty),
                                                    sline, sloc, "sch_r");
            PirValueId m_val  = gvn_emit_const_before(ctx, b, j_io, w_ty, mask,
                                                      sline, sloc, "sch_m");
            PirValueId sh     = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_SHR, w_ty, w_ty,
                                                    PIR_FLAG_NONE, pir_op_val(m_val, w_ty),
                                                    pir_op_val(u, w_ty), sline, sloc, "sch_s");
            PirValueId bit    = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_AND, w_ty, w_ty,
                                                    PIR_FLAG_NONE, pir_op_val(sh, w_ty),
                                                    pir_op_imm_i(1u, false, w_ty),
                                                    sline, sloc, "sch_b");
            PirValueId bit8   = gvn_emit_un_before(ctx, b, j_io, PIR_OP_TRUNC, i8_ty,
                                                   pir_op_val(bit, w_ty), sline, sloc, "sch_b8");
            matched           = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_AND, i8_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(in_rng, i8_ty),
                                                    pir_op_val(bit8, i8_ty), sline, sloc, "sch_hit");
        } else {
            uint64_t mask = 0u;
            for (uint64_t k = 0u; k < lit_len; ++k) {
                mask |= (UINT64_C(1) << (uint32_t)(lit[k] - min_ch));
            }
            PirValueId d      = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_SUB, w_ty, w_ty,
                                                    PIR_FLAG_NONE, pir_op_val(u, w_ty),
                                                    pir_op_imm_i((uint64_t)min_ch, false, w_ty),
                                                    sline, sloc, "sch_d");
            PirValueId in_rng = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_CMP_LT_U, w_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(d, w_ty),
                                                    pir_op_imm_i((uint64_t)W, false, w_ty),
                                                    sline, sloc, "sch_r");
            PirValueId m_val  = gvn_emit_const_before(ctx, b, j_io, w_ty, mask,
                                                      sline, sloc, "sch_m");
            PirValueId sh     = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_SHR, w_ty, w_ty,
                                                    PIR_FLAG_NONE, pir_op_val(m_val, w_ty),
                                                    pir_op_val(d, w_ty), sline, sloc, "sch_s");
            PirValueId bit    = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_AND, w_ty, w_ty,
                                                    PIR_FLAG_NONE, pir_op_val(sh, w_ty),
                                                    pir_op_imm_i(1u, false, w_ty),
                                                    sline, sloc, "sch_b");
            PirValueId bit8   = gvn_emit_un_before(ctx, b, j_io, PIR_OP_TRUNC, i8_ty,
                                                   pir_op_val(bit, w_ty), sline, sloc, "sch_b8");
            PirValueId hit_m  = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_AND, i8_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(in_rng, i8_ty),
                                                    pir_op_val(bit8, i8_ty), sline, sloc, "sch_hm");
            PirValueId is_nul = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_CMP_EQ, i8_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(c8, i8_ty),
                                                    pir_op_imm_i(0u, false, i8_ty),
                                                    sline, sloc, "sch_z");
            matched           = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_OR, i8_ty, i8_ty,
                                                    PIR_FLAG_NONE, pir_op_val(hit_m, i8_ty),
                                                    pir_op_val(is_nul, i8_ty),
                                                    sline, sloc, "sch_hit");
        }
        PirInst *cins = &ctx->fn->insts.data[cmp_iid];
        /* matched == 1 iff strchr != NULL, matched == 0 iff strchr == NULL. */
        cins->ty          = i8_ty;
        cins->flags       = PIR_FLAG_NONE;
        cins->operands[0] = pir_op_val(matched, i8_ty);
        cins->operands[1] = pir_op_imm_i(0u, false, i8_ty);
        if (ctx->use_counts && matched < ctx->nvals) ctx->use_counts[matched]++;
    }

    PirInst *ins = &ctx->fn->insts.data[iid];
    ins->op            = PIR_OP_CONST;
    ins->ty            = ptr_ty;
    ins->flags         = PIR_FLAG_NONE;
    ins->operand_count = 1u;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = pir_op_imm_i(0u, false, ptr_ty);
    ctx->changed       = true;
    return true;
}

static bool gvn_try_lower_string_builtin(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInstId iid) {
    const PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->unwind_lpad_id != 0u || ins->results[1] != PIR_INVALID_ID ||
        ins->operand_count < 2u ||
        ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        ins->operands[0].u.sym.offset != 0 ||
        ins->operands[0].u.sym.id >= ctx->mod->funcs.len) {
        return false;
    }
    const PirFunction *callee = &ctx->mod->funcs.data[ins->operands[0].u.sym.id];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u || !callee->name ||
        ins->operand_count != callee->param_count + 1u) {
        return false;
    }
    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        if (callee->params[k].abi_kind != PIR_PARAM_NORMAL ||
            callee->params[k].abi_byval_size != 0u ||
            callee->params[k].abi_stack_align != 0u ||
            callee->params[k].abi_force_stack ||
            callee->params[k].abi_group_words != 0u) {
            return false;
        }
    }

    PirType ptr_ty  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);
    PirType cint_ty = gvn_c_int_type(ctx->target);
    PirType idx_ty  = pir_ptr_idx_type(ctx->target->ptr_bytes);
    uint32_t ptr_bits = (uint32_t)ctx->target->ptr_bytes * 8u;
    uint32_t sline  = ins->src_line;
    uint32_t sloc   = ins->loc_idx;
    const char *nm  = callee->name;

    /* (a) strlen(s) == 0 / strlen(s) != 0 -> load.i8(s) == 0 / != 0 (single-use cmp) */
    if (strcmp(nm, "strlen") == 0 && callee->param_count == 1u &&
        pir_fn_ret_count(callee) == 1u && ins->results[0] != PIR_INVALID_ID &&
        pir_type_eq(callee->params[0].type, ptr_ty) &&
        pir_type_eq(callee->ret_type, idx_ty)) {
        PirOperand s_op = ins->operands[1];
        pir_op_strip_call_meta(&s_op);
        if (!gvn_str_ptr_is_as0(ctx, s_op)) return false;
        PirInstId cmp_iid = PIR_INVALID_ID;
        if (!gvn_find_single_zero_cmp_use(ctx, b, *j_io, ins->results[0], false, &cmp_iid)) {
            return false;
        }
        PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, s_op, 0u, sline, sloc, "slz_c");
        PirInst *cins = &ctx->fn->insts.data[cmp_iid];
        cins->ty          = i8_ty;
        cins->flags       = PIR_FLAG_NONE;
        cins->operands[0] = pir_op_val(ch, i8_ty);
        cins->operands[1] = pir_op_imm_i(0u, false, i8_ty);
        if (ctx->use_counts && ch < ctx->nvals) ctx->use_counts[ch]++;

        PirInst *mut = &ctx->fn->insts.data[iid];
        mut->op            = PIR_OP_ZEXT;
        mut->ty            = idx_ty;
        mut->flags         = PIR_FLAG_NONE;
        mut->operand_count = 1u;
        mut->operands      = pir_alloc_ops(ctx->mod, 1u);
        mut->operands[0]   = pir_op_val(ch, i8_ty);
        ctx->changed       = true;
        return true;
    }

    /* (b1) strcmp(s1, s2) */
    if (strcmp(nm, "strcmp") == 0 && callee->param_count == 2u &&
        pir_fn_ret_count(callee) == 1u && ins->results[0] != PIR_INVALID_ID &&
        pir_type_eq(callee->params[0].type, ptr_ty) &&
        pir_type_eq(callee->params[1].type, ptr_ty) &&
        pir_type_eq(callee->ret_type, cint_ty)) {
        PirOperand a0 = ins->operands[1];
        PirOperand a1 = ins->operands[2];
        pir_op_strip_call_meta(&a0);
        pir_op_strip_call_meta(&a1);
        if (!gvn_str_ptr_is_as0(ctx, a0) || !gvn_str_ptr_is_as0(ctx, a1)) return false;

        uint64_t l0 = 0u, l1 = 0u;
        bool ro0 = gvn_eval_rodata_strlen(ctx, a0, &l0);
        bool ro1 = gvn_eval_rodata_strlen(ctx, a1, &l1);

        /* Compile-time constant fold strcmp(@lit0, @lit1). */
        if (ro0 && ro1 && l0 <= 64u && l1 <= 64u) {
            uint8_t b0[65], b1[65];
            if (gvn_read_rodata_bytes(ctx, a0, b0, l0 + 1u) &&
                gvn_read_rodata_bytes(ctx, a1, b1, l1 + 1u)) {
                int diff = 0;
                uint64_t nmin = (l0 < l1) ? l0 : l1;
                for (uint64_t k = 0u; k <= nmin; ++k) {
                    if (b0[k] != b1[k]) {
                        diff = (int)b0[k] - (int)b1[k];
                        break;
                    }
                }
                uint32_t cbits = pir_scalar_int_bits(cint_ty);
                rewrite_to_const_int(ctx, &ctx->fn->insts.data[iid],
                                     (uint64_t)(int64_t)diff & pir_mask_bits(cbits), cint_ty);
                ctx->changed = true;
                return true;
            }
        }

        /* strcmp(s, "") -> zext.c_int(load.i8(s)); strcmp("", s) -> 0 - zext.c_int(load.i8(s)). */
        if (ro1 && l1 == 0u) {
            PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, a0, 0u, sline, sloc, "scmp_c");
            PirInst *mut = &ctx->fn->insts.data[iid];
            mut->op            = PIR_OP_ZEXT;
            mut->ty            = cint_ty;
            mut->flags         = PIR_FLAG_NONE;
            mut->operand_count = 1u;
            mut->operands      = pir_alloc_ops(ctx->mod, 1u);
            mut->operands[0]   = pir_op_val(ch, i8_ty);
            ctx->changed       = true;
            return true;
        }
        if (ro0 && l0 == 0u) {
            PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, a1, 0u, sline, sloc, "scmp_c");
            PirValueId zv = gvn_emit_un_before(ctx, b, j_io, PIR_OP_ZEXT, cint_ty,
                                               pir_op_val(ch, i8_ty), sline, sloc, "scmp_z");
            PirInst *mut = &ctx->fn->insts.data[iid];
            mut->op            = PIR_OP_SUB;
            mut->ty            = cint_ty;
            mut->flags         = PIR_FLAG_NONE;
            mut->operand_count = 2u;
            mut->operands      = pir_alloc_ops(ctx->mod, 2u);
            mut->operands[0]   = pir_op_imm_i(0u, false, cint_ty);
            mut->operands[1]   = pir_op_val(zv, cint_ty);
            ctx->changed       = true;
            return true;
        }

        /* strcmp(s, @lit) == 0 / != 0 for 1 <= len <= 3 when s is proven to have >= len+1 bytes. */
        if ((ro1 && l1 >= 1u && l1 <= 3u) || (ro0 && l0 >= 1u && l0 <= 3u)) {
            PirOperand s_op   = ro1 ? a0 : a1;
            PirOperand lit_op = ro1 ? a1 : a0;
            uint64_t llen     = ro1 ? l1 : l0;
            uint64_t need     = llen + 1u;
            PirInstId cmp_iid = PIR_INVALID_ID;
            uint8_t lbytes[4];
            if (gvn_str_ptr_proven_bytes(ctx, s_op, need) &&
                gvn_find_single_zero_cmp_use(ctx, b, *j_io, ins->results[0], false, &cmp_iid) &&
                gvn_read_rodata_bytes(ctx, lit_op, lbytes, need) && lbytes[llen] == 0u) {
                PirValueId acc = PIR_INVALID_ID;
                for (uint64_t k = 0u; k < need; ++k) {
                    PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, s_op, k,
                                                            sline, sloc, "scmp_b");
                    PirValueId term = ch;
                    if (lbytes[k] != 0u) {
                        term = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_XOR, i8_ty, i8_ty,
                                                   PIR_FLAG_NONE, pir_op_val(ch, i8_ty),
                                                   pir_op_imm_i((uint64_t)lbytes[k], false, i8_ty),
                                                   sline, sloc, "scmp_x");
                    }
                    if (acc == PIR_INVALID_ID) {
                        acc = term;
                    } else {
                        acc = gvn_emit_bin_before(ctx, b, j_io, PIR_OP_OR, i8_ty, i8_ty,
                                                  PIR_FLAG_NONE, pir_op_val(acc, i8_ty),
                                                  pir_op_val(term, i8_ty),
                                                  sline, sloc, "scmp_o");
                    }
                }
                PirInst *cins = &ctx->fn->insts.data[cmp_iid];
                cins->ty          = i8_ty;
                cins->flags       = PIR_FLAG_NONE;
                cins->operands[0] = pir_op_val(acc, i8_ty);
                cins->operands[1] = pir_op_imm_i(0u, false, i8_ty);
                if (ctx->use_counts && acc < ctx->nvals) ctx->use_counts[acc]++;

                PirInst *mut = &ctx->fn->insts.data[iid];
                mut->op            = PIR_OP_ZEXT;
                mut->ty            = cint_ty;
                mut->flags         = PIR_FLAG_NONE;
                mut->operand_count = 1u;
                mut->operands      = pir_alloc_ops(ctx->mod, 1u);
                mut->operands[0]   = pir_op_val(acc, i8_ty);
                ctx->changed       = true;
                return true;
            }
        }
        return false;
    }

    /* (b2) strncmp(s1, s2, n) for n == 0 or (n == 1 with rodata arg) */
    if (strcmp(nm, "strncmp") == 0 && callee->param_count == 3u &&
        pir_fn_ret_count(callee) == 1u && ins->results[0] != PIR_INVALID_ID &&
        pir_type_eq(callee->params[0].type, ptr_ty) &&
        pir_type_eq(callee->params[1].type, ptr_ty) &&
        pir_type_eq(callee->params[2].type, idx_ty) &&
        pir_type_eq(callee->ret_type, cint_ty)) {
        uint64_t nval = 0u;
        if (!get_int_const(ctx, ins->operands[3], ptr_bits, &nval)) return false;
        if (nval == 0u) {
            rewrite_to_const_int(ctx, &ctx->fn->insts.data[iid], 0u, cint_ty);
            ctx->changed = true;
            return true;
        }
        PirOperand a0 = ins->operands[1];
        PirOperand a1 = ins->operands[2];
        pir_op_strip_call_meta(&a0);
        pir_op_strip_call_meta(&a1);
        if (!gvn_str_ptr_is_as0(ctx, a0) || !gvn_str_ptr_is_as0(ctx, a1)) return false;
        if (nval == 1u) {
            uint8_t b0 = 0u;
            bool ro1 = gvn_read_rodata_bytes(ctx, a1, &b0, 1u);
            if (ro1) {
                PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, a0, 0u,
                                                        sline, sloc, "sncmp_c");
                if (b0 == 0u) {
                    PirInst *mut = &ctx->fn->insts.data[iid];
                    mut->op            = PIR_OP_ZEXT;
                    mut->ty            = cint_ty;
                    mut->flags         = PIR_FLAG_NONE;
                    mut->operand_count = 1u;
                    mut->operands      = pir_alloc_ops(ctx->mod, 1u);
                    mut->operands[0]   = pir_op_val(ch, i8_ty);
                } else {
                    PirValueId zv = gvn_emit_un_before(ctx, b, j_io, PIR_OP_ZEXT, cint_ty,
                                                       pir_op_val(ch, i8_ty),
                                                       sline, sloc, "sncmp_z");
                    PirInst *mut = &ctx->fn->insts.data[iid];
                    mut->op            = PIR_OP_SUB;
                    mut->ty            = cint_ty;
                    mut->flags         = PIR_FLAG_NONE;
                    mut->operand_count = 2u;
                    mut->operands      = pir_alloc_ops(ctx->mod, 2u);
                    mut->operands[0]   = pir_op_val(zv, cint_ty);
                    mut->operands[1]   = pir_op_imm_i((uint64_t)b0, false, cint_ty);
                }
                ctx->changed = true;
                return true;
            }
            bool ro0 = gvn_read_rodata_bytes(ctx, a0, &b0, 1u);
            if (ro0) {
                PirValueId ch = gvn_emit_load_i8_before(ctx, b, j_io, a1, 0u,
                                                        sline, sloc, "sncmp_c");
                PirValueId zv = gvn_emit_un_before(ctx, b, j_io, PIR_OP_ZEXT, cint_ty,
                                                   pir_op_val(ch, i8_ty),
                                                   sline, sloc, "sncmp_z");
                PirInst *mut = &ctx->fn->insts.data[iid];
                mut->op            = PIR_OP_SUB;
                mut->ty            = cint_ty;
                mut->flags         = PIR_FLAG_NONE;
                mut->operand_count = 2u;
                mut->operands      = pir_alloc_ops(ctx->mod, 2u);
                mut->operands[0]   = pir_op_imm_i((uint64_t)b0, false, cint_ty);
                mut->operands[1]   = pir_op_val(zv, cint_ty);
                ctx->changed       = true;
                return true;
            }
        }
        return false;
    }

    /* (c) strcpy(dst, @lit) -> inline constant stores or memcpy(dst, @lit, L + 1) */
    if (strcmp(nm, "strcpy") == 0 && callee->param_count == 2u &&
        pir_fn_ret_count(callee) == 1u &&
        pir_type_eq(callee->params[0].type, ptr_ty) &&
        pir_type_eq(callee->params[1].type, ptr_ty) &&
        pir_type_eq(callee->ret_type, ptr_ty)) {
        PirOperand dst_op = ins->operands[1];
        PirOperand src_op = ins->operands[2];
        pir_op_strip_call_meta(&dst_op);
        pir_op_strip_call_meta(&src_op);
        if (!gvn_str_ptr_is_as0(ctx, dst_op) || !gvn_str_ptr_is_as0(ctx, src_op)) return false;
        uint64_t lit_len = 0u;
        if (!gvn_eval_rodata_strlen(ctx, src_op, &lit_len) || lit_len > 32u) return false;
        return gvn_try_lower_strcpy_const(ctx, b, j_io, iid, dst_op, src_op, lit_len);
    }

    /* (d) strchr(@lit, c) == NULL / != NULL -> target-width bitmask test */
    if (strcmp(nm, "strchr") == 0 && callee->param_count == 2u &&
        pir_fn_ret_count(callee) == 1u && ins->results[0] != PIR_INVALID_ID &&
        pir_type_eq(callee->params[0].type, ptr_ty) &&
        pir_type_eq(callee->params[1].type, cint_ty) &&
        pir_type_eq(callee->ret_type, ptr_ty)) {
        PirOperand lit_op = ins->operands[1];
        PirOperand ch_op  = ins->operands[2];
        pir_op_strip_call_meta(&lit_op);
        pir_op_strip_call_meta(&ch_op);
        if (!gvn_str_ptr_is_as0(ctx, lit_op)) return false;
        uint64_t lit_len = 0u;
        if (!gvn_eval_rodata_strlen(ctx, lit_op, &lit_len) || lit_len > 32u) return false;
        return gvn_try_lower_strchr_null_cmp(ctx, b, j_io, iid, lit_op, ch_op, lit_len);
    }

    return false;
}

static void gvn_walk_dom_tree(GvnCtx *ctx, PirBlockId root_b) {
    typedef struct {
        PirBlockId b;
        uint32_t   next_child;
        uint32_t   saved_len;
        uint32_t   saved_undo_len;
        uint32_t   saved_rel_len;
        uint32_t   saved_diff_len;
        uint32_t   saved_nn_len;
        uint32_t   saved_mload_undo;
        uint32_t   saved_mstore_undo;
        bool       entered;
    } GvnFrame;
    PIR_VEC(GvnFrame) stk = {0};
    GvnFrame init = { root_b, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, false };
    PIR_VEC_PUSH(&stk, init);
    if (ctx->aggressive) {
        gvn_seed_self_bounded_phi_ranges(ctx);
        gvn_analyze_phi_intervals(ctx);
    }

    while (stk.len > 0u) {
        GvnFrame *fr = &stk.data[stk.len - 1u];
        PirBlockId b = fr->b;
        if (!fr->entered) {
            fr->entered           = true;
            fr->saved_len         = ctx->table.len;
            fr->saved_undo_len    = ctx->range_undo.len;
            fr->saved_rel_len     = ctx->sym_rels.len;
            fr->saved_diff_len    = ctx->sym_diffs.len;
            fr->saved_nn_len      = ctx->nonnull_undo.len;
            fr->saved_mload_undo  = ctx->mem_load_undo.len;
            fr->saved_mstore_undo = ctx->mem_store_undo.len;
            if (ctx->aggressive) {
                if (ctx->target && b != root_b &&
                    (ctx->mem_loads.len > 0u || ctx->mem_stores.len > 0u)) {
                    gvn_mem_enter_block(ctx, b);
                }
                gvn_apply_dom_branch_facts(ctx, b);
                gvn_apply_merge_phi_ranges(ctx, b);
                gvn_apply_loop_iv_ranges(ctx, b);
            }
            uint32_t post_enter_mload_undo  = ctx->mem_load_undo.len;
            uint32_t post_enter_mstore_undo = ctx->mem_store_undo.len;
            uint32_t j_pre_params           = 0u;

            for (uint32_t j = 0u; j < ctx->fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = ctx->fn->blocks.data[b].insts.data[j];
                PirInst *ins = &ctx->fn->insts.data[iid];
                bool track_mut = !ctx->changed;
                PirOpcode pre_op = ins->op;
                uint32_t pre_flags = ins->flags;
                uint32_t pre_oc = ins->operand_count;
                uint32_t pre_sig = ins->sig_id;
                uint64_t pre_imm = ins->imm_u64;
                uint32_t pre_ni = ctx->fn->insts.len;
                PirOperand pre_ops[3];
                if (track_mut) {
                    uint32_t ncopy = pre_oc < 3u ? pre_oc : 3u;
                    for (uint32_t k = 0u; k < ncopy; ++k) pre_ops[k] = ins->operands[k];
                }
                do {
                resolve_ops(ctx, ins->operands, ins->operand_count);

                /* Devirtualize direct call_indirect/tailcall_indirect (addr @fn) -> call/tailcall @fn. */
                if (ctx->aggressive &&
                    (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT ||
                     ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                    ins->operand_count >= 1u &&
                    ins->sig_id < ctx->mod->sigs.len) {
                    PirOperand fn_sym;
                    bool have_sym = false;
                    if (ins->operands[0].kind == PIR_OPER_SYM &&
                        ins->operands[0].u.sym.is_func &&
                        ins->operands[0].u.sym.offset == 0 &&
                        ins->operands[0].u.sym.id < ctx->mod->funcs.len) {
                        fn_sym = ins->operands[0];
                        have_sym = true;
                    } else if ((ins->op == PIR_OP_CALL_INDIRECT ||
                                ins->op == PIR_OP_TAILCALL_INDIRECT) &&
                               ins->operands[0].kind == PIR_OPER_VAL) {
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
                                    fn_sym = fdef->operands[0];
                                    have_sym = true;
                                }
                            }
                        }
                    }
                    if (have_sym) {
                        const PirFunction *callee = &ctx->mod->funcs.data[fn_sym.u.sym.id];
                        const PirSigDef *sig = &ctx->mod->sigs.data[ins->sig_id];
                        if (!callee->is_variadic && pir_sig_matches_callee(sig, callee)) {
                            if (ins->op == PIR_OP_CALL_INDIRECT) ins->op = PIR_OP_CALL;
                            else if (ins->op == PIR_OP_TAILCALL_INDIRECT) ins->op = PIR_OP_TAILCALL;
                            ins->operands[0] = fn_sym;
                            ins->sig_id      = PIR_INVALID_ID;
                        }
                    }
                }

                /* Lower external C fabs/fabsf (and macOS sqrt/sqrtf) to hardware PIR ops,
                 * and fold constant rodata strlen(@lit) to a compile-time constant. */
                if (ctx->aggressive && ins->op == PIR_OP_CALL &&
                    ins->operand_count == 2u && ins->sig_id == PIR_INVALID_ID &&
                    ins->unwind_lpad_id == 0u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                    ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
                    ins->operands[0].u.sym.offset == 0 &&
                    ins->operands[0].u.sym.id < ctx->mod->funcs.len) {
                    const PirFunction *callee = &ctx->mod->funcs.data[ins->operands[0].u.sym.id];
                    if (!callee->is_defined && !callee->is_weak_extern &&
                        callee->cc == PIR_CC_C && !callee->is_variadic &&
                        callee->cabi_ret.kind == PIR_CABI_RET_NONE &&
                        callee->param_count == 1u &&
                        callee->params[0].abi_kind == PIR_PARAM_NORMAL &&
                        pir_fn_ret_count(callee) == 1u && callee->name) {
                        bool hw_fp = (ctx->target && ctx->target->caps.has_hw_fabs_fsqrt);
                        bool is_fabs64 = hw_fp && strcmp(callee->name, "fabs") == 0 &&
                                         pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F64)) &&
                                         pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F64));
                        bool is_fabs32 = hw_fp && strcmp(callee->name, "fabsf") == 0 &&
                                         pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F32)) &&
                                         pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F32));
                        bool is_macos = (ctx->target && ctx->target->os == PIR_OS_MACOS);
                        bool is_sqrt64 = hw_fp && is_macos && strcmp(callee->name, "sqrt") == 0 &&
                                         pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F64)) &&
                                         pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F64));
                        bool is_sqrt32 = hw_fp && is_macos && strcmp(callee->name, "sqrtf") == 0 &&
                                         pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F32)) &&
                                         pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F32));
                        uint32_t ret_bits = pir_scalar_int_bits(callee->ret_type);
                        uint32_t ptr_bits = ctx->target ? ((uint32_t)ctx->target->ptr_bytes * 8u) : 64u;
                        if (is_fabs64 || is_fabs32 || is_sqrt64 || is_sqrt32) {
                            ins->op            = (is_fabs64 || is_fabs32) ? PIR_OP_FABS : PIR_OP_FSQRT;
                            ins->ty            = callee->ret_type;
                            ins->flags         = PIR_FLAG_NONE;
                            ins->operands[0]   = ins->operands[1];
                            pir_op_strip_call_meta(&ins->operands[0]);
                            ins->operand_count = 1u;
                        } else if (strcmp(callee->name, "strlen") == 0 &&
                                   pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_PTR)) &&
                                   ret_bits > 0u && ret_bits == ptr_bits) {
                            uint64_t slen = 0u;
                            if (gvn_eval_rodata_strlen(ctx, ins->operands[1], &slen) &&
                                slen <= pir_mask_bits(ret_bits)) {
                                rewrite_to_const_int(ctx, ins, slen, callee->ret_type);
                            }
                        }
                    }
                }

                if (ctx->aggressive && ctx->target && ins->op == PIR_OP_CALL) {
                    (void)gvn_try_lower_string_builtin(ctx, b, &j, iid);
                    ins = &ctx->fn->insts.data[iid];
                }

                if (ins->op == PIR_OP_COPY && ins->operand_count == 1u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[0] < ctx->nvals) {
                    if (ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < ctx->nvals) {
                        PirValueId sv = ins->operands[0].u.val;
                        gvn_set_alias(ctx, ins->results[0], sv);
                        if (ctx->consts[sv].is_int || ctx->consts[sv].is_float) {
                            ctx->consts[ins->results[0]] = ctx->consts[sv];
                        }
                        break;
                    }
                    pir_init_materialize_inst(ctx->mod, ins, ins->ty, ins->operands[0]);
                }

                if (ins->op == PIR_OP_CONST && ins->results[0] < ctx->nvals) {
                    if (ins->operands[0].kind == PIR_OPER_IMM_INT &&
                        pir_scalar_int_bits(ins->ty) > 0u) {
                        uint64_t v = ins->operands[0].u.imm_int.is_negative
                                     ? (0u - ins->operands[0].u.imm_int.lo)
                                     : ins->operands[0].u.imm_int.lo;
                        ctx->consts[ins->results[0]].is_int = true;
                        ctx->consts[ins->results[0]].bits   = v;
                    } else if (ins->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                               ins->ty.kind == PIR_TYPE_SCALAR &&
                               (ins->ty.u.scalar == PIR_SCALAR_F32 || ins->ty.u.scalar == PIR_SCALAR_F64)) {
                        PirOperand fop = ins->operands[0];
                        fop.type = ins->ty;
                        ctx->consts[ins->results[0]].is_float = true;
                        ctx->consts[ins->results[0]].fbits    = pir_imm_float_bits(&fop);
                    }
                }

                if (try_fold_const_int_op(ctx, ins)) {
                    break;
                }
                if (ins->op == PIR_OP_LOAD && gvn_try_fold_rodata_load(ctx, ins)) {
                    break;
                }
                if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE ||
                     ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                     ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U) &&
                    gvn_try_fold_ptr_null_cmp(ctx, ins)) {
                    break;
                }
                if (ctx->aggressive && ins->op == PIR_OP_SHR) {
                    gvn_try_fold_o3_popcnt64(ctx, ins);
                }
                if (ctx->aggressive && ins->op == PIR_OP_SHR) {
                    gvn_try_fold_swar_ctz_bytes(ctx, b, &j, iid);
                    ins = &ctx->fn->insts.data[iid];
                }
                if (ctx->aggressive && (ins->op == PIR_OP_ADD || ins->op == PIR_OP_OR)) {
                    if (gvn_try_fold_schoolbook_mul128(ctx, b, &j, iid)) {
                        break;
                    }
                    ins = &ctx->fn->insts.data[iid];
                    gvn_try_fold_ilog32(ctx, b, &j, iid);
                    ins = &ctx->fn->insts.data[iid];
                }
                if (ctx->aggressive && ins->op == PIR_OP_LOAD) {
                    gvn_try_fold_o3_debruijn_ctz64(ctx, b, &j, iid);
                    ins = &ctx->fn->insts.data[iid];
                }
                if (ctx->aggressive) {
                    gvn_propagate_divrem_range(ctx, ins);
                }
                if (try_simplify_identity(ctx, b, &j, iid)) {
                    break;
                }
                ins = &ctx->fn->insts.data[iid];
                propagate_int_imms(ctx, ins);
                if (ctx->aggressive && ctx->target && ctx->target->caps.has_hw_bitrev &&
                    (ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR || ins->op == PIR_OP_ADD ||
                     ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR || ins->op == PIR_OP_BSWAP)) {
                    gvn_try_fold_bitrev(ctx, ins);
                }
                if (ctx->aggressive) {
                    try_reassoc_ptr_add(ctx, b, &j, iid);
                    ins = &ctx->fn->insts.data[iid];
                    if (ctx->target && (ins->op == PIR_OP_OR || ins->op == PIR_OP_ADD)) {
                        gvn_try_fold_byte_load_merge(ctx, b, &j, iid);
                        ins = &ctx->fn->insts.data[iid];
                    }
                    gvn_propagate_inst_range(ctx, ins);
                }

                /* Scoped dominator-tree range-aware disjoint-offset load forwarding & store invalidation. */
                if (ctx->aggressive && ctx->target &&
                    (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE ||
                     ctx->mem_loads.len > 0u || ctx->mem_stores.len > 0u)) {
                    uint32_t meff = pir_inst_effects(ctx->mod, ctx->fn, ins);
                    if (ins->op == PIR_OP_STORE) {
                        if ((meff & PIR_EFF_MEM_BARRIER) != 0u) {
                            gvn_mem_clear_all(ctx);
                        } else {
                            uint32_t ssz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
                            if (ssz == 0u) {
                                gvn_mem_clear_all(ctx);
                            } else {
                                PirPtrInfo st_pi = pir_alias_decompose(ctx->fn, ins->operands[1],
                                                                       ctx->target->ptr_bytes);
                                gvn_mem_kill_clobbered(ctx, ins->operands[1], &st_pi, ssz, ins->tbaa);

                                if (ins->flags == PIR_FLAG_NONE && ctx->mem_stores.len < 64u) {
                                    GvnActiveStore as_e;
                                    as_e.ptr      = ins->operands[1];
                                    as_e.ptr_info = st_pi;
                                    as_e.val      = ins->operands[0];
                                    as_e.ty       = ins->ty;
                                    as_e.size     = ssz;
                                    as_e.align    = ins->align;
                                    as_e.tbaa     = ins->tbaa;
                                    gvn_mem_store_push(ctx, as_e);
                                }
                            }
                        }
                    } else if (ins->op == PIR_OP_LOAD) {
                        if ((meff & PIR_EFF_MEM_BARRIER) != 0u) {
                            gvn_mem_clear_all(ctx);
                        } else if (ins->flags == PIR_FLAG_NONE &&
                                   (meff & PIR_EFF_MAY_TRAP) == 0u &&
                                   ins->results[0] != PIR_INVALID_ID &&
                                   ins->results[1] == PIR_INVALID_ID) {
                            uint32_t lsz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
                            bool fwd = false;
                            if (lsz > 0u) {
                                PirPtrInfo lpi = pir_alias_decompose(ctx->fn, ins->operands[0],
                                                                     ctx->target->ptr_bytes);
                                for (uint32_t sk = ctx->mem_stores.len; sk > 0u; --sk) {
                                    const GvnActiveStore *as_e = &ctx->mem_stores.data[sk - 1u];
                                    if (as_e->size == lsz && pir_type_eq(as_e->ty, ins->ty) &&
                                        pir_type_eq(as_e->ptr.type, ins->operands[0].type) &&
                                        gvn_align_compatible(as_e->align, ins->align) &&
                                        (pir_operand_eq_exact(as_e->ptr, ins->operands[0]) ||
                                         pir_alias_query_cached(ctx->mod, as_e->ptr, &as_e->ptr_info,
                                                                as_e->size, ins->operands[0], &lpi,
                                                                lsz, ctx->target->ptr_bytes) == PIR_ALIAS_MUST)) {
                                        if (as_e->val.kind == PIR_OPER_VAL) {
                                            PirValueId sv = resolve_alias(ctx, as_e->val.u.val);
                                            if (sv < ctx->nvals &&
                                                pir_type_eq(ctx->fn->values.data[sv].type, ins->ty)) {
                                                gvn_set_alias(ctx, ins->results[0], sv);
                                                fwd = true;
                                            }
                                        } else {
                                            pir_init_materialize_inst(ctx->mod, ins, ins->ty, as_e->val);
                                            if (ins->op == PIR_OP_CONST && ins->results[0] < ctx->nvals) {
                                                if (ins->operands[0].kind == PIR_OPER_IMM_INT &&
                                                    pir_scalar_int_bits(ins->ty) > 0u) {
                                                    uint64_t cv = ins->operands[0].u.imm_int.is_negative
                                                        ? (0u - ins->operands[0].u.imm_int.lo)
                                                        : ins->operands[0].u.imm_int.lo;
                                                    ctx->consts[ins->results[0]].is_int = true;
                                                    ctx->consts[ins->results[0]].bits   = cv;
                                                } else if (ins->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                                                           ins->ty.kind == PIR_TYPE_SCALAR &&
                                                           (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                                                            ins->ty.u.scalar == PIR_SCALAR_F64)) {
                                                    PirOperand fop = ins->operands[0];
                                                    fop.type = ins->ty;
                                                    ctx->consts[ins->results[0]].is_float = true;
                                                    ctx->consts[ins->results[0]].fbits    = pir_imm_float_bits(&fop);
                                                }
                                            }
                                            ctx->changed = true;
                                            fwd = true;
                                        }
                                        break;
                                    }
                                }
                                if (!fwd && ctx->dom_field_store_cnt > 0u) {
                                    if (lpi.kind == PIR_PTR_ALLOCA && lpi.has_offset) {
                                        for (uint32_t fsi = 0u; fsi < ctx->dom_field_store_cnt; ++fsi) {
                                            const GvnDomFieldStore *fs = &ctx->dom_field_stores[fsi];
                                            if (fs->alloca_iid != lpi.obj_id ||
                                                fs->offset != lpi.offset ||
                                                fs->size != lsz ||
                                                !pir_type_eq(fs->ty, ins->ty) ||
                                                !gvn_align_compatible(fs->align, ins->align)) {
                                                continue;
                                            }
                                            if (fs->store_blk == b ||
                                                !pir_dom_dominates(ctx->dom, fs->store_blk, b)) {
                                                continue;
                                            }
                                            if (fs->store_val.kind == PIR_OPER_VAL) {
                                                PirValueId sv = resolve_alias(ctx, fs->store_val.u.val);
                                                if (sv < ctx->nvals &&
                                                    pir_type_eq(ctx->fn->values.data[sv].type, ins->ty)) {
                                                    gvn_set_alias(ctx, ins->results[0], sv);
                                                    fwd = true;
                                                }
                                            } else {
                                                pir_init_materialize_inst(ctx->mod, ins, ins->ty,
                                                                          fs->store_val);
                                                if (ins->op == PIR_OP_CONST &&
                                                    ins->results[0] < ctx->nvals) {
                                                    if (ins->operands[0].kind == PIR_OPER_IMM_INT &&
                                                        pir_scalar_int_bits(ins->ty) > 0u) {
                                                        uint64_t cv = ins->operands[0].u.imm_int.is_negative
                                                            ? (0u - ins->operands[0].u.imm_int.lo)
                                                            : ins->operands[0].u.imm_int.lo;
                                                        ctx->consts[ins->results[0]].is_int = true;
                                                        ctx->consts[ins->results[0]].bits   = cv;
                                                    } else if (ins->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                                                               ins->ty.kind == PIR_TYPE_SCALAR &&
                                                               (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                                                                ins->ty.u.scalar == PIR_SCALAR_F64)) {
                                                        PirOperand fop = ins->operands[0];
                                                        fop.type = ins->ty;
                                                        ctx->consts[ins->results[0]].is_float = true;
                                                        ctx->consts[ins->results[0]].fbits    = pir_imm_float_bits(&fop);
                                                    }
                                                }
                                                ctx->changed = true;
                                                fwd = true;
                                            }
                                            if (fwd) break;
                                        }
                                    }
                                }
                                if (!fwd) {
                                    for (uint32_t lk = ctx->mem_loads.len; lk > 0u; --lk) {
                                        const GvnActiveLoad *al_e = &ctx->mem_loads.data[lk - 1u];
                                        PirValueId lv = resolve_alias(ctx, al_e->val);
                                        if (al_e->size == lsz && lv < ctx->nvals &&
                                            pir_type_eq(al_e->ty, ins->ty) &&
                                            pir_type_eq(ctx->fn->values.data[lv].type, ins->ty) &&
                                            pir_type_eq(al_e->ptr.type, ins->operands[0].type) &&
                                            gvn_align_compatible(al_e->align, ins->align) &&
                                            (pir_operand_eq_exact(al_e->ptr, ins->operands[0]) ||
                                             pir_alias_query_cached(ctx->mod, al_e->ptr, &al_e->ptr_info,
                                                                    al_e->size, ins->operands[0], &lpi,
                                                                    lsz, ctx->target->ptr_bytes) == PIR_ALIAS_MUST)) {
                                            gvn_set_alias(ctx, ins->results[0], lv);
                                            fwd = true;
                                            break;
                                        }
                                    }
                                }
                                if (!fwd && b != 0u && ctx->cfg->preds[b].len == 2u) {
                                    fwd = gvn_try_diamond_load_pre(
                                        ctx, b, j, iid, &lpi, lsz,
                                        fr->saved_mload_undo, post_enter_mload_undo,
                                        fr->saved_mstore_undo, post_enter_mstore_undo,
                                        &j_pre_params);
                                    ins = &ctx->fn->insts.data[iid];
                                }
                                if (fwd) break;
                                if (ctx->mem_loads.len < 64u) {
                                    GvnActiveLoad al_e;
                                    al_e.ptr      = ins->operands[0];
                                    al_e.ptr_info = lpi;
                                    al_e.val      = ins->results[0];
                                    al_e.ty       = ins->ty;
                                    al_e.size     = lsz;
                                    al_e.align    = ins->align;
                                    al_e.tbaa     = ins->tbaa;
                                    gvn_mem_load_push(ctx, al_e);
                                }
                            }
                        }
                    } else if ((meff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                        gvn_mem_clear_all(ctx);
                    }
                }

                if (!is_gvn_eligible(ctx->mod, ctx->fn, ins)) break;

                PirOperand canon[3];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) canon[k] = ins->operands[k];
                if (ins->operand_count == 2u && is_commutative(ins) && op_less(canon[1], canon[0])) {
                    PirOperand tmp = canon[0];
                    canon[0] = canon[1];
                    canon[1] = tmp;
                }

                const GvnEntry *existing_e = gvn_lookup_entry(ctx, ins, canon);
                if (existing_e != NULL) {
                    if (ins->results[1] != PIR_INVALID_ID) {
                        if (existing_e->val_id2 != PIR_INVALID_ID) {
                            PirValueId v0 = resolve_alias(ctx, existing_e->val_id);
                            PirValueId v1 = resolve_alias(ctx, existing_e->val_id2);
                            if (ins->results[0] < ctx->nvals) gvn_set_alias(ctx, ins->results[0], v0);
                            if (ins->results[1] < ctx->nvals) gvn_set_alias(ctx, ins->results[1], v1);
                        }
                    } else {
                        /* Preserve [unsafe_s]/[unsafe_u] when CSE-ing an identical add/sub/mul
                         * in the SAME basic block with no intervening trap/call/barrier/volatile
                         * (never hoist UB flags from a conditional child into a dominating block). */
                        uint32_t add_ub = ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U);
                        if (add_ub != 0u &&
                            (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                             ins->op == PIR_OP_MUL)) {
                            PirValueId ev = resolve_alias(ctx, existing_e->val_id);
                            if (ev < ctx->fn->values.len &&
                                ctx->fn->values.data[ev].def_block == b) {
                                PirInstId edid = ctx->fn->values.data[ev].def_inst;
                                if (edid != PIR_INVALID_ID && edid < ctx->fn->insts.len) {
                                    PirInst *e_ins = &ctx->fn->insts.data[edid];
                                    if (e_ins->op == ins->op && (add_ub & ~e_ins->flags) != 0u) {
                                        bool safe_same_blk = false;
                                        const PirBlock *cur_blk = &ctx->fn->blocks.data[b];
                                        for (uint32_t k = j; k > 0u; --k) {
                                            PirInstId mid_id = cur_blk->insts.data[k - 1u];
                                            if (mid_id == edid) {
                                                safe_same_blk = true;
                                                break;
                                            }
                                            const PirInst *mid = &ctx->fn->insts.data[mid_id];
                                            uint32_t meff = pir_inst_effects(ctx->mod, ctx->fn, mid);
                                            if ((meff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                                                         PIR_EFF_MEM_BARRIER)) != 0u ||
                                                mid->op == PIR_OP_TRAP ||
                                                (mid->flags & PIR_FLAG_VOLATILE) != 0u) {
                                                break;
                                            }
                                        }
                                        if (safe_same_blk) {
                                            e_ins->flags |= add_ub;
                                        }
                                    }
                                }
                            }
                        }
                        gvn_alias_and_neutralize(ctx, ins, ins->results[0], existing_e->val_id);
                    }
                } else {
                    gvn_insert_entry2(ctx, ins, canon, ins->results[0], ins->results[1]);
                }
                } while (0);
                if (track_mut && !ctx->changed) {
                    const PirInst *post = &ctx->fn->insts.data[iid];
                    if (ctx->fn->insts.len != pre_ni || post->op != pre_op ||
                        post->flags != pre_flags || post->operand_count != pre_oc ||
                        post->sig_id != pre_sig || post->imm_u64 != pre_imm) {
                        ctx->changed = true;
                    } else {
                        uint32_t nchk = pre_oc < 3u ? pre_oc : 3u;
                        for (uint32_t k = 0u; k < nchk; ++k) {
                            if (!pir_operand_eq_exact(post->operands[k], pre_ops[k])) {
                                ctx->changed = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (ctx->aggressive && ctx->fn->blocks.data[b].insts.len > 0u) {
                PirBlock *bcur = &ctx->fn->blocks.data[b];
                PirInst *bterm = &ctx->fn->insts.data[bcur->insts.data[bcur->insts.len - 1u]];
                gvn_propagate_term_edge_args(ctx, b, bterm);
            }
        }
        if (fr->next_child < ctx->dom->children[b].len) {
            PirBlockId child = ctx->dom->children[b].data[fr->next_child++];
            GvnFrame cf = { child, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, false };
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
            while (ctx->range_undo.len > fr->saved_undo_len) {
                ctx->range_undo.len--;
                GvnRangeUndo u = ctx->range_undo.data[ctx->range_undo.len];
                ctx->ranges[u.val] = u.prev;
            }
            ctx->sym_rels.len  = fr->saved_rel_len;
            ctx->sym_diffs.len = fr->saved_diff_len;
            while (ctx->nonnull_undo.len > fr->saved_nn_len) {
                ctx->nonnull_undo.len--;
                PirValueId nv = ctx->nonnull_undo.data[ctx->nonnull_undo.len];
                if (ctx->nonnull && nv < ctx->nvals) {
                    ctx->nonnull[nv] = false;
                }
            }
            gvn_mem_load_undo_to(ctx, fr->saved_mload_undo);
            gvn_mem_store_undo_to(ctx, fr->saved_mstore_undo);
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

/* Backward demanded-bits cleanup: eliminate redundant zext.iM(trunc.iN(w)) and
 * redundant masking and.iM(w, C) when upper/cleared bits are never observed by any use. */
static uint64_t gvn_fill_down_mask(uint64_t m) {
    if (m == 0u) return 0u;
    m |= m >> 1u;
    m |= m >> 2u;
    m |= m >> 4u;
    m |= m >> 8u;
    m |= m >> 16u;
    m |= m >> 32u;
    return m;
}

static bool gvn_strip_dead_zext_trunc(PirFunction *fn, const PirCfg *cfg) {
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    if (nv == 0u || nb == 0u || cfg->rpo_len == 0u) return false;

    uint64_t *dem = (uint64_t *)calloc(nv, sizeof(uint64_t));
    if (!dem) abort();

    /* Walk reachable blocks in reverse-RPO (postorder) to propagate demanded bits backwards. */
    for (uint32_t ri = cfg->rpo_len; ri-- > 0u; ) {
        PirBlockId b = cfg->rpo[ri];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId pv = blk->params.data[k];
            if (pv < nv) {
                uint32_t pb = pir_scalar_int_bits(fn->values.data[pv].type);
                dem[pv] = (pb > 0u) ? pir_mask_bits(pb) : UINT64_MAX;
            }
        }
        for (uint32_t j = blk->insts.len; j > 0u; --j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j - 1u]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        PirValueId av = bt->args[a].u.val;
                        uint32_t ab = pir_scalar_int_bits(fn->values.data[av].type);
                        dem[av] |= (ab > 0u) ? pir_mask_bits(ab) : UINT64_MAX;
                    }
                }
            }
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;

            PirValueId rv = ins->results[0];
            uint32_t rbits = (rv != PIR_INVALID_ID && rv < nv)
                ? pir_scalar_int_bits(fn->values.data[rv].type) : 0u;
            uint64_t d = (rv != PIR_INVALID_ID && rv < nv) ? dem[rv] : 0u;
            uint32_t trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U |
                                 PIR_FLAG_UNSAFE | PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U;
            bool handled = false;

            if (rv != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID && rbits > 0u &&
                (ins->flags & trap_mask) == 0u) {
                uint64_t rmask = pir_mask_bits(rbits);
                d &= rmask;
                if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                        dem[ins->operands[0].u.val] |= d;
                    }
                    handled = true;
                } else if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                        dem[ins->operands[0].u.val] |= (d & rmask);
                    }
                    handled = true;
                } else if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                        uint32_t sbits = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
                        if (sbits > 0u) {
                            dem[ins->operands[0].u.val] |= (d & pir_mask_bits(sbits));
                        } else {
                            dem[ins->operands[0].u.val] |= UINT64_MAX;
                        }
                    }
                    handled = true;
                } else if ((ins->op == PIR_OP_XOR || ins->op == PIR_OP_OR || ins->op == PIR_OP_AND) &&
                           ins->operand_count == 2u) {
                    uint64_t c0 = 0u, c1 = 0u;
                    bool k0 = pir_op_const_int(fn, ins->operands[0], &c0);
                    bool k1 = pir_op_const_int(fn, ins->operands[1], &c1);
                    if (ins->op == PIR_OP_AND && k1 && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nv) {
                        dem[ins->operands[0].u.val] |= (d & c1 & rmask);
                        handled = true;
                    } else if (ins->op == PIR_OP_AND && k0 && ins->operands[1].kind == PIR_OPER_VAL &&
                               ins->operands[1].u.val < nv) {
                        dem[ins->operands[1].u.val] |= (d & c0 & rmask);
                        handled = true;
                    } else if (ins->op == PIR_OP_OR && k1 && ins->operands[0].kind == PIR_OPER_VAL &&
                               ins->operands[0].u.val < nv) {
                        dem[ins->operands[0].u.val] |= (d & (~c1) & rmask);
                        handled = true;
                    } else if (ins->op == PIR_OP_OR && k0 && ins->operands[1].kind == PIR_OPER_VAL &&
                               ins->operands[1].u.val < nv) {
                        dem[ins->operands[1].u.val] |= (d & (~c0) & rmask);
                        handled = true;
                    } else {
                        for (uint32_t a = 0u; a < 2u; ++a) {
                            if (ins->operands[a].kind == PIR_OPER_VAL && ins->operands[a].u.val < nv) {
                                dem[ins->operands[a].u.val] |= d;
                            }
                        }
                        handled = true;
                    }
                } else if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
                    uint64_t sh = 0u;
                    if (pir_op_const_int(fn, ins->operands[1], &sh) && sh < rbits) {
                        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                            dem[ins->operands[0].u.val] |= (d >> sh);
                        }
                        handled = true;
                    }
                } else if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
                    uint64_t sh = 0u;
                    if (pir_op_const_int(fn, ins->operands[1], &sh) && sh < rbits) {
                        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                            dem[ins->operands[0].u.val] |= ((d << sh) & rmask);
                        }
                        handled = true;
                    }
                } else if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
                           ins->operand_count == 2u) {
                    uint64_t hm = gvn_fill_down_mask(d) & rmask;
                    for (uint32_t a = 0u; a < 2u; ++a) {
                        if (ins->operands[a].kind == PIR_OPER_VAL && ins->operands[a].u.val < nv) {
                            dem[ins->operands[a].u.val] |= hm;
                        }
                    }
                    handled = true;
                } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                        uint32_t cb = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
                        dem[ins->operands[0].u.val] |= (cb > 0u) ? pir_mask_bits(cb) : UINT64_MAX;
                    }
                    for (uint32_t a = 1u; a < 3u; ++a) {
                        if (ins->operands[a].kind == PIR_OPER_VAL && ins->operands[a].u.val < nv) {
                            dem[ins->operands[a].u.val] |= d;
                        }
                    }
                    handled = true;
                }
            }

            if (!handled) {
                for (uint32_t a = 0u; a < ins->operand_count; ++a) {
                    if (ins->operands[a].kind == PIR_OPER_VAL && ins->operands[a].u.val < nv) {
                        PirValueId av = ins->operands[a].u.val;
                        uint32_t ab = pir_scalar_int_bits(fn->values.data[av].type);
                        dem[av] |= (ab > 0u) ? pir_mask_bits(ab) : UINT64_MAX;
                    }
                }
            }
        }
    }

    /* Replace redundant zext(trunc(w)) and redundant and(w, C) when upper/cleared bits are dead. */
    PirValueId *rep = (PirValueId *)malloc(nv * sizeof(PirValueId));
    if (!rep) abort();
    for (uint32_t v = 0u; v < nv; ++v) rep[v] = PIR_INVALID_ID;
    bool any = false;

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            PirValueId rv = ins->results[0];
            if (rv == PIR_INVALID_ID || rv >= nv || dem[rv] == 0u) continue;
            uint32_t rbits = pir_scalar_int_bits(ins->ty);
            if (rbits == 0u) continue;
            uint64_t rmask = pir_mask_bits(rbits);
            uint64_t d = dem[rv] & rmask;

            if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId tv = ins->operands[0].u.val;
                PirInstId td = fn->values.data[tv].def_inst;
                if (td != PIR_INVALID_ID) {
                    const PirInst *ti = &fn->insts.data[td];
                    if (ti->op == PIR_OP_TRUNC && ti->operand_count == 1u &&
                        ti->operands[0].kind == PIR_OPER_VAL && ti->operands[0].u.val < nv &&
                        pir_type_eq(ti->operands[0].type, ins->ty)) {
                        uint32_t mbits = pir_scalar_int_bits(ti->ty);
                        if (mbits > 0u && mbits < rbits && (d & ~pir_mask_bits(mbits)) == 0u) {
                            PirValueId w = ti->operands[0].u.val;
                            while (w < nv && rep[w] != PIR_INVALID_ID) w = rep[w];
                            if (w != rv) {
                                rep[rv] = w;
                                any = true;
                            }
                        }
                    }
                }
            } else if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
                uint64_t mc = 0u;
                PirValueId w = PIR_INVALID_ID;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                    pir_op_const_int(fn, ins->operands[1], &mc) && (d & ~mc) == 0u) {
                    w = ins->operands[0].u.val;
                } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nv &&
                           pir_op_const_int(fn, ins->operands[0], &mc) && (d & ~mc) == 0u) {
                    w = ins->operands[1].u.val;
                }
                if (w != PIR_INVALID_ID) {
                    while (w < nv && rep[w] != PIR_INVALID_ID) w = rep[w];
                    if (w != rv) {
                        rep[rv] = w;
                        any = true;
                    }
                }
            }
        }
    }

    if (any) {
        pir_fn_apply_val_alias(fn, rep, nv);
    }

    free(rep);
    free(dem);
    return any;
}

static bool gvn_is_float_pm_one_op(const PirFunction *fn, PirOperand op, PirScalarType sk) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_CONST &&
            fn->insts.data[did].operand_count == 1u) {
            op = fn->insts.data[did].operands[0];
        }
    }
    if (op.kind != PIR_OPER_IMM_FLOAT) return false;
    op.type = pir_type_scalar(sk);
    uint64_t b = pir_imm_float_bits(&op);
    if (sk == PIR_SCALAR_F32) return (b & 0x7FFFFFFFu) == 0x3F800000u;
    return (b & UINT64_C(0x7FFFFFFFFFFFFFFF)) == UINT64_C(0x3FF0000000000000);
}

/* When >= 2 [fast] fdivs in the same basic block share the same non-constant divisor %d,
 * compute `%inv = fdiv [fast] 1.0, %d` once before the first one and multiply each numerator
 * by `%inv`. Strictly gated on PIR_FLAG_FAST. */
static bool gvn_cse_fast_fdiv(PirModule *mod, PirFunction *fn) {
    bool changed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        uint32_t ninst = fn->blocks.data[b].insts.len;
        if (ninst < 3u) continue;
        for (uint32_t i = 0u; i + 1u < fn->blocks.data[b].insts.len; ++i) {
            PirInstId iid0 = fn->blocks.data[b].insts.data[i];
            const PirInst *ins0 = &fn->insts.data[iid0];
            if (ins0->op != PIR_OP_FDIV || (ins0->flags & PIR_FLAG_FAST) == 0u ||
                ins0->operand_count != 2u || ins0->operands[1].kind != PIR_OPER_VAL) {
                continue;
            }
            if (ins0->ty.kind != PIR_TYPE_SCALAR ||
                (ins0->ty.u.scalar != PIR_SCALAR_F32 && ins0->ty.u.scalar != PIR_SCALAR_F64)) {
                continue;
            }
            if (gvn_is_float_pm_one_op(fn, ins0->operands[0], ins0->ty.u.scalar)) continue;

            PirType fty = ins0->ty;
            PirValueId dv = ins0->operands[1].u.val;
            uint32_t flg = ins0->flags;
            uint32_t ln  = ins0->src_line;
            uint32_t lc  = ins0->loc_idx;

            uint32_t cnt = 1u;
            for (uint32_t k = i + 1u; k + 1u < fn->blocks.data[b].insts.len; ++k) {
                const PirInst *ik = &fn->insts.data[fn->blocks.data[b].insts.data[k]];
                if (ik->op == PIR_OP_FDIV && (ik->flags & PIR_FLAG_FAST) != 0u &&
                    ik->operand_count == 2u && pir_type_eq(ik->ty, fty) &&
                    ik->operands[1].kind == PIR_OPER_VAL && ik->operands[1].u.val == dv &&
                    !gvn_is_float_pm_one_op(fn, ik->operands[0], fty.u.scalar)) {
                    cnt++;
                }
            }
            if (cnt < 2u) continue;

            uint64_t one_bits = (fty.u.scalar == PIR_SCALAR_F32)
                              ? UINT64_C(0x3F800000) : UINT64_C(0x3FF0000000000000);
            PirOperand one_op = make_float_imm(one_bits, fty);
            PirOperand den_op = pir_op_val(dv, fty);

            /* Check if an earlier `fdiv [fast] 1.0, %d` already exists in this block. */
            PirValueId inv_v = PIR_INVALID_ID;
            for (uint32_t p = 0u; p < i; ++p) {
                const PirInst *pi = &fn->insts.data[fn->blocks.data[b].insts.data[p]];
                if (pi->op == PIR_OP_FDIV && (pi->flags & PIR_FLAG_FAST) != 0u &&
                    pi->operand_count == 2u && pir_type_eq(pi->ty, fty) &&
                    pi->results[0] != PIR_INVALID_ID &&
                    pir_operand_eq_exact(pi->operands[0], one_op) &&
                    pir_operand_eq_exact(pi->operands[1], den_op)) {
                    inv_v = pi->results[0];
                    break;
                }
            }
            if (inv_v == PIR_INVALID_ID) {
                inv_v = pir_fn_new_val(mod, fn, "grcp", fty, b, PIR_INVALID_ID, 0u);
                PirInst ri = pir_make_inst(PIR_OP_FDIV, fty, ln, lc);
                ri.flags         = flg;
                ri.operand_count = 2u;
                ri.operands      = pir_alloc_ops(mod, 2u);
                ri.operands[0]   = one_op;
                ri.operands[1]   = den_op;
                ri.results[0]    = inv_v;
                pir_block_insert_inst_at(fn, b, i, ri);
                i++; /* i now points to original ins0 */
            }
            PirOperand inv_op = pir_op_val(inv_v, fty);
            for (uint32_t k = i; k + 1u < fn->blocks.data[b].insts.len; ++k) {
                PirInst *ik = &fn->insts.data[fn->blocks.data[b].insts.data[k]];
                if (ik->op == PIR_OP_FDIV && (ik->flags & PIR_FLAG_FAST) != 0u &&
                    ik->operand_count == 2u && pir_type_eq(ik->ty, fty) &&
                    ik->operands[1].kind == PIR_OPER_VAL && ik->operands[1].u.val == dv &&
                    !gvn_is_float_pm_one_op(fn, ik->operands[0], fty.u.scalar)) {
                    ik->op          = PIR_OP_FMUL;
                    ik->operands[1] = inv_op;
                }
            }
            changed = true;
        }
    }
    return changed;
}

typedef struct {
    uint32_t bits;
    int64_t  lo;
    int64_t  hi;
    bool     ok;
    bool     has_write;
    bool     has_range;
    bool     full;
} GvnAllocaCand;

static bool gvn_offset_is_multiple(const PirFunction *fn, PirOperand op,
                                   uint32_t elem_size, int depth) {
    if (elem_size <= 1u) return true;
    if (depth >= 8) return false;
    int64_t kc = 0;
    if (pir_op_const_i64(fn, op, &kc)) {
        return (kc % (int64_t)elem_size) == 0;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if ((d->op == PIR_OP_COPY || d->op == PIR_OP_SEXT || d->op == PIR_OP_ZEXT) &&
        d->operand_count >= 1u) {
        return gvn_offset_is_multiple(fn, d->operands[0], elem_size, depth + 1);
    }
    if (d->op == PIR_OP_TRUNC && d->operand_count == 1u &&
        pir_scalar_int_bits(d->ty) >= 8u) {
        return gvn_offset_is_multiple(fn, d->operands[0], elem_size, depth + 1);
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        int64_t sh = 0;
        if (pir_op_const_i64(fn, d->operands[1], &sh)) {
            uint32_t sbits = pir_scalar_int_bits(d->ty);
            if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u && sbits > 0u) {
                sh = (int64_t)((uint64_t)sh & (uint64_t)(sbits - 1u));
            }
            if (sh == 0) {
                return gvn_offset_is_multiple(fn, d->operands[0], elem_size, depth + 1);
            }
            if (sh >= 1 && (uint64_t)sh < 63u &&
                ((UINT64_C(1) << (uint32_t)sh) >= (uint64_t)elem_size)) {
                return true;
            }
        }
        return false;
    }
    if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        int64_t mc = 0;
        if (pir_op_const_i64(fn, d->operands[1], &mc) && (mc % (int64_t)elem_size) == 0) {
            return true;
        }
        if (pir_op_const_i64(fn, d->operands[0], &mc) && (mc % (int64_t)elem_size) == 0) {
            return true;
        }
        return gvn_offset_is_multiple(fn, d->operands[0], elem_size, depth + 1) ||
               gvn_offset_is_multiple(fn, d->operands[1], elem_size, depth + 1);
    }
    if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
        return gvn_offset_is_multiple(fn, d->operands[0], elem_size, depth + 1) &&
               gvn_offset_is_multiple(fn, d->operands[1], elem_size, depth + 1);
    }
    return false;
}

static void gvn_disqualify_alloca_ops(const PirOperand *ops, uint32_t cnt,
                                      const int32_t *val_map, uint32_t nvals,
                                      GvnAllocaCand *cands) {
    for (uint32_t k = 0u; k < cnt; ++k) {
        if (ops[k].kind == PIR_OPER_VAL && ops[k].u.val < nvals) {
            int32_t ci = val_map[ops[k].u.val];
            if (ci >= 0) cands[ci].ok = false;
        }
    }
}

/* Return: 0 = unknown/full, 1 = pending (depends on tracked alloca with no range yet), 2 = bounded. */
static int gvn_alloca_stored_val_range(GvnCtx *ctx, PirOperand op, uint32_t bits,
                                       const int32_t *val_map, const GvnAllocaCand *cands,
                                       int64_t *lo_out, int64_t *hi_out, int depth) {
    if (gvn_static_val_range(ctx, op, bits, lo_out, hi_out, 0)) {
        return 2;
    }
    if (depth > 2 || op.kind != PIR_OPER_VAL || op.u.val >= ctx->init_nvals) {
        return 0;
    }
    PirValueId v = op.u.val;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did != PIR_INVALID_ID && did < ctx->fn->insts.len) {
        const PirInst *d = &ctx->fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count >= 1u) {
            return gvn_alloca_stored_val_range(ctx, d->operands[0], bits,
                                               val_map, cands, lo_out, hi_out, depth + 1);
        }
        if (d->op == PIR_OP_LOAD && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < ctx->init_nvals) {
            int32_t sci = val_map[d->operands[0].u.val];
            if (sci >= 0 && cands[sci].ok && cands[sci].bits == bits && !cands[sci].full) {
                if (!cands[sci].has_range) return 1;
                *lo_out = cands[sci].lo;
                *hi_out = cands[sci].hi;
                return 2;
            }
        }
        return 0;
    }
    /* Block parameter (e.g. loop-promoted scalar from a tracked alloca): join incoming edges. */
    PirBlockId db = ctx->fn->values.data[v].def_block;
    if (depth == 0 && db != PIR_INVALID_ID && db != 0u && db < ctx->fn->blocks.len) {
        const PirBlock *mblk = &ctx->fn->blocks.data[db];
        const PirBlockIdVec *preds = &ctx->cfg->preds[db];
        uint32_t pidx = ctx->fn->values.data[v].param_index;
        if (pidx < mblk->params.len && mblk->params.data[pidx] == v &&
            preds->len >= 2u && preds->len <= 8u) {
            int64_t ulo = gvn_smax(bits), uhi = gvn_smin(bits);
            bool any_b = false;
            bool any_p = false;
            for (uint32_t pi = 0u; pi < preds->len; ++pi) {
                const PirBranchTarget *mbt = pir_edge_get_unique_target(ctx->fn, preds->data[pi], db);
                if (!mbt || mbt->arg_count != mblk->params.len) return 0;
                PirOperand marg = mbt->args[pidx];
                if (marg.kind == PIR_OPER_VAL && marg.u.val == v) continue;
                int64_t alo = 0, ahi = 0;
                int st = gvn_alloca_stored_val_range(ctx, marg, bits, val_map, cands,
                                                     &alo, &ahi, depth + 1);
                if (st == 0) return 0;
                if (st == 1) {
                    any_p = true;
                } else {
                    if (alo < ulo) ulo = alo;
                    if (ahi > uhi) uhi = ahi;
                    any_b = true;
                }
            }
            if (any_b) {
                *lo_out = ulo;
                *hi_out = uhi;
                return 2;
            }
            return any_p ? 1 : 0;
        }
    }
    return 0;
}

static bool gvn_analyze_local_alloca_ranges_with(GvnCtx *ctx, int32_t *val_map, uint32_t ncand) {
    const PirFunction *fn = ctx->fn;
    uint32_t nvals = ctx->init_nvals;

    GvnAllocaCand *cands = (GvnAllocaCand *)calloc((size_t)ncand, sizeof(GvnAllocaCand));
    if (!cands) abort();
    for (uint32_t ci = 0u; ci < ncand; ++ci) cands[ci].ok = true;

    /* Verify non-escape and uniform scalar integer type T on every use.
     * Pre-detect same-block raw-copy load/store pairs (e.g. expand_small_mem_copies
     * lowering memcpy/memmove of i32[4] to load.i64 + store.i64 on 64-bit targets). */
    bool *is_raw_copy_ld = (bool *)calloc((size_t)fn->insts.len, sizeof(bool));
    bool *is_raw_copy_st = (bool *)calloc((size_t)fn->insts.len, sizeof(bool));
    if (!is_raw_copy_ld || !is_raw_copy_st) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_STORE || ins->operand_count != 2u ||
                (ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                continue;
            }
            if (ins->operands[0].kind != PIR_OPER_VAL || ins->operands[0].u.val >= nvals ||
                ins->operands[1].kind != PIR_OPER_VAL || ins->operands[1].u.val >= nvals) {
                continue;
            }
            int32_t ci_dst = val_map[ins->operands[1].u.val];
            if (ci_dst < 0) continue;
            PirValueId lv = ins->operands[0].u.val;
            if (ctx->use_counts[lv] != 1u || fn->values.data[lv].def_block != b) continue;
            PirInstId ldid = fn->values.data[lv].def_inst;
            if (ldid == PIR_INVALID_ID || ldid >= fn->insts.len) continue;
            const PirInst *ld = &fn->insts.data[ldid];
            uint32_t cbits = pir_scalar_int_bits(ins->ty);
            if (ld->op != PIR_OP_LOAD || ld->operand_count != 1u ||
                (ld->flags & PIR_FLAG_VOLATILE) != 0u || ld->results[1] != PIR_INVALID_ID ||
                !pir_type_eq(ld->ty, ins->ty) ||
                (cbits != 16u && cbits != 32u && cbits != 64u) ||
                ld->operands[0].kind != PIR_OPER_VAL || ld->operands[0].u.val >= nvals) {
                continue;
            }
            int32_t ci_src = val_map[ld->operands[0].u.val];
            if (ci_src >= 0 && ci_src != ci_dst) {
                is_raw_copy_ld[ldid] = true;
                is_raw_copy_st[iid]  = true;
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (pir_inst_is_dbg(ins)) continue;

            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                gvn_disqualify_alloca_ops(bt->args, bt->arg_count, val_map, nvals, cands);
            }

            if ((ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                (ins->op == PIR_OP_BITCAST && ins->operand_count == 1u &&
                 ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
                 ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                 ins->operands[0].type.u.scalar == PIR_SCALAR_PTR)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                gvn_disqualify_alloca_ops(&ins->operands[1], 1u, val_map, nvals, cands);
                continue;
            }
            if (ins->op == PIR_OP_LOAD && ins->operand_count == 1u) {
                if (is_raw_copy_ld[iid]) continue;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[0].u.val];
                    if (ci >= 0 && cands[ci].ok) {
                        uint32_t lb = pir_scalar_int_bits(ins->ty);
                        bool ok_ty = ((ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                                      ins->results[1] == PIR_INVALID_ID &&
                                      (lb == 8u || lb == 16u || lb == 32u || lb == 64u) &&
                                      (ins->align == 0u || ins->align >= lb / 8u));
                        if (!ok_ty) {
                            cands[ci].ok = false;
                        } else if (cands[ci].bits == 0u) {
                            cands[ci].bits = lb;
                        } else if (cands[ci].bits != lb) {
                            cands[ci].ok = false;
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                /* Stored value containing an alloca pointer escapes that alloca. */
                gvn_disqualify_alloca_ops(&ins->operands[0], 1u, val_map, nvals, cands);
                if (is_raw_copy_st[iid]) {
                    int32_t ci_dst = val_map[ins->operands[1].u.val];
                    if (ci_dst >= 0 && cands[ci_dst].ok) {
                        cands[ci_dst].has_write = true;
                    }
                    continue;
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci >= 0 && cands[ci].ok) {
                        uint32_t sb = pir_scalar_int_bits(ins->ty);
                        bool ok_ty = ((ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                                      (sb == 8u || sb == 16u || sb == 32u || sb == 64u) &&
                                      (ins->align == 0u || ins->align >= sb / 8u));
                        if (!ok_ty) {
                            cands[ci].ok = false;
                        } else if (cands[ci].bits == 0u) {
                            cands[ci].bits = sb;
                        } else if (cands[ci].bits != sb) {
                            cands[ci].ok = false;
                        }
                        if (cands[ci].ok) cands[ci].has_write = true;
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_CALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(ctx->mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count == 4u) {
                    gvn_disqualify_alloca_ops(&ins->operands[2], 2u, val_map, nvals, cands);
                    if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                        int32_t ci = val_map[ins->operands[1].u.val];
                        if (ci >= 0 && cands[ci].ok) {
                            bool ret_used = (ins->results[0] != PIR_INVALID_ID &&
                                             ins->results[0] < nvals &&
                                             ctx->use_counts[ins->results[0]] > 0u);
                            uint64_t fill_v = 1u;
                            uint64_t len_v  = 0u;
                            if (ret_used ||
                                !pir_op_const_int(fn, ins->operands[2], &fill_v) ||
                                (fill_v & 0xffu) != 0u ||
                                !pir_op_const_int(fn, ins->operands[3], &len_v)) {
                                cands[ci].ok = false;
                            } else {
                                cands[ci].has_write = true;
                            }
                        }
                    }
                    continue;
                }
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                    ins->operand_count == 4u) {
                    gvn_disqualify_alloca_ops(&ins->operands[3], 1u, val_map, nvals, cands);
                    int32_t ci_dst = (ins->operands[1].kind == PIR_OPER_VAL &&
                                      ins->operands[1].u.val < nvals)
                                     ? val_map[ins->operands[1].u.val] : -1;
                    int32_t ci_src = (ins->operands[2].kind == PIR_OPER_VAL &&
                                      ins->operands[2].u.val < nvals)
                                     ? val_map[ins->operands[2].u.val] : -1;
                    if (ci_dst >= 0 && cands[ci_dst].ok) {
                        bool ret_used = (ins->results[0] != PIR_INVALID_ID &&
                                         ins->results[0] < nvals &&
                                         ctx->use_counts[ins->results[0]] > 0u);
                        uint64_t len_v = 0u;
                        if (ret_used || ci_src < 0 ||
                            !pir_op_const_int(fn, ins->operands[3], &len_v)) {
                            cands[ci_dst].ok = false;
                        } else {
                            cands[ci_dst].has_write = true;
                        }
                    }
                    continue;
                }
            }
            gvn_disqualify_alloca_ops(ins->operands, ins->operand_count, val_map, nvals, cands);
        }
    }

    for (uint32_t ci = 0u; ci < ncand; ++ci) {
        if (cands[ci].bits == 0u || !cands[ci].has_write) {
            cands[ci].ok = false;
        }
    }

    /* 3. Verify every PTR_ADD offset, raw-copy chunk, and memset/memcpy length is aligned to sizeof(T). */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_STORE && is_raw_copy_st[iid]) {
                int32_t ci_dst = val_map[ins->operands[1].u.val];
                const PirInst *ld = &fn->insts.data[fn->values.data[ins->operands[0].u.val].def_inst];
                int32_t ci_src = val_map[ld->operands[0].u.val];
                if (ci_dst >= 0 && cands[ci_dst].ok) {
                    uint32_t cbits = pir_scalar_int_bits(ins->ty);
                    uint32_t esz   = cands[ci_dst].bits / 8u;
                    if (ci_src < 0 || !cands[ci_src].ok ||
                        cands[ci_src].bits != cands[ci_dst].bits ||
                        cbits < cands[ci_dst].bits || (cbits % cands[ci_dst].bits) != 0u ||
                        (ins->align != 0u && ins->align < esz) ||
                        (ld->align != 0u && ld->align < esz)) {
                        cands[ci_dst].ok = false;
                    }
                }
            } else if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                int32_t ci = val_map[ins->operands[0].u.val];
                if (ci >= 0 && cands[ci].ok) {
                    uint32_t esz = cands[ci].bits / 8u;
                    if (!gvn_offset_is_multiple(fn, ins->operands[1], esz, 0)) {
                        cands[ci].ok = false;
                    }
                }
            } else if (ins->op == PIR_OP_CALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(ctx->mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count == 4u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci >= 0 && cands[ci].ok) {
                        uint64_t len_v = 0u;
                        uint32_t esz = cands[ci].bits / 8u;
                        if (!pir_op_const_int(fn, ins->operands[3], &len_v) ||
                            (len_v % (uint64_t)esz) != 0u) {
                            cands[ci].ok = false;
                        }
                    }
                } else if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                           ins->operand_count == 4u &&
                           ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val < nvals) {
                    int32_t ci_dst = val_map[ins->operands[1].u.val];
                    int32_t ci_src = (ins->operands[2].kind == PIR_OPER_VAL &&
                                      ins->operands[2].u.val < nvals)
                                     ? val_map[ins->operands[2].u.val] : -1;
                    if (ci_dst >= 0 && cands[ci_dst].ok) {
                        uint64_t len_v = 0u;
                        uint32_t esz = cands[ci_dst].bits / 8u;
                        if (ci_src < 0 || !cands[ci_src].ok ||
                            cands[ci_src].bits != cands[ci_dst].bits ||
                            !pir_op_const_int(fn, ins->operands[3], &len_v) ||
                            (len_v % (uint64_t)esz) != 0u) {
                            cands[ci_dst].ok = false;
                        }
                    }
                }
            }
        }
    }

    bool any_ok = false;
    for (uint32_t ci = 0u; ci < ncand; ++ci) {
        if (cands[ci].ok) {
            cands[ci].lo = gvn_smax(cands[ci].bits);
            cands[ci].hi = gvn_smin(cands[ci].bits);
            any_ok = true;
        }
    }
    if (!any_ok) {
        free(is_raw_copy_st);
        free(is_raw_copy_ld);
        free(cands);
        return false;
    }

    /* 4. Bounded fixed-point (up to 8 iterations) joining all writes into each tracked alloca.
     * If the fixed-point does not stabilize within 8 iterations, conservatively bail out. */
    bool converged = false;
    for (uint32_t iter = 0u; iter < 8u; ++iter) {
        bool iter_chg = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            if (!ctx->cfg->reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci < 0 || !cands[ci].ok || cands[ci].full) continue;
                    if (is_raw_copy_st[iid]) {
                        const PirInst *ld = &fn->insts.data[fn->values.data[ins->operands[0].u.val].def_inst];
                        int32_t ci_src = val_map[ld->operands[0].u.val];
                        if (ci_src < 0 || !cands[ci_src].ok || cands[ci_src].full ||
                            cands[ci_src].bits != cands[ci].bits) {
                            cands[ci].full = true;
                            iter_chg = true;
                        } else if (cands[ci_src].has_range) {
                            int64_t vlo = cands[ci_src].lo;
                            int64_t vhi = cands[ci_src].hi;
                            if (!cands[ci].has_range || vlo < cands[ci].lo || vhi > cands[ci].hi) {
                                if (!cands[ci].has_range) {
                                    cands[ci].lo = vlo;
                                    cands[ci].hi = vhi;
                                    cands[ci].has_range = true;
                                } else {
                                    if (vlo < cands[ci].lo) cands[ci].lo = vlo;
                                    if (vhi > cands[ci].hi) cands[ci].hi = vhi;
                                }
                                iter_chg = true;
                            }
                        }
                        continue;
                    }
                    int64_t vlo = 0, vhi = 0;
                    int st = gvn_alloca_stored_val_range(ctx, ins->operands[0], cands[ci].bits,
                                                         val_map, cands, &vlo, &vhi, 0);
                    if (st == 0) {
                        cands[ci].full = true;
                        iter_chg = true;
                    } else if (st == 2) {
                        if (!cands[ci].has_range || vlo < cands[ci].lo || vhi > cands[ci].hi) {
                            if (!cands[ci].has_range) {
                                cands[ci].lo = vlo;
                                cands[ci].hi = vhi;
                                cands[ci].has_range = true;
                            } else {
                                if (vlo < cands[ci].lo) cands[ci].lo = vlo;
                                if (vhi > cands[ci].hi) cands[ci].hi = vhi;
                            }
                            iter_chg = true;
                        }
                    }
                } else if (ins->op == PIR_OP_CALL) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(ctx->mod, ins);
                    if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count == 4u &&
                        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                        int32_t ci = val_map[ins->operands[1].u.val];
                        if (ci < 0 || !cands[ci].ok || cands[ci].full) continue;
                        if (!cands[ci].has_range || 0 < cands[ci].lo || 0 > cands[ci].hi) {
                            if (!cands[ci].has_range) {
                                cands[ci].lo = 0;
                                cands[ci].hi = 0;
                                cands[ci].has_range = true;
                            } else {
                                if (0 < cands[ci].lo) cands[ci].lo = 0;
                                if (0 > cands[ci].hi) cands[ci].hi = 0;
                            }
                            iter_chg = true;
                        }
                    } else if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                               ins->operand_count == 4u &&
                               ins->operands[1].kind == PIR_OPER_VAL &&
                               ins->operands[1].u.val < nvals &&
                               ins->operands[2].kind == PIR_OPER_VAL &&
                               ins->operands[2].u.val < nvals) {
                        int32_t ci_dst = val_map[ins->operands[1].u.val];
                        int32_t ci_src = val_map[ins->operands[2].u.val];
                        if (ci_dst < 0 || !cands[ci_dst].ok || cands[ci_dst].full) continue;
                        if (ci_src < 0 || !cands[ci_src].ok || cands[ci_src].full ||
                            cands[ci_src].bits != cands[ci_dst].bits) {
                            cands[ci_dst].full = true;
                            iter_chg = true;
                        } else if (cands[ci_src].has_range) {
                            int64_t vlo = cands[ci_src].lo;
                            int64_t vhi = cands[ci_src].hi;
                            if (!cands[ci_dst].has_range || vlo < cands[ci_dst].lo ||
                                vhi > cands[ci_dst].hi) {
                                if (!cands[ci_dst].has_range) {
                                    cands[ci_dst].lo = vlo;
                                    cands[ci_dst].hi = vhi;
                                    cands[ci_dst].has_range = true;
                                } else {
                                    if (vlo < cands[ci_dst].lo) cands[ci_dst].lo = vlo;
                                    if (vhi > cands[ci_dst].hi) cands[ci_dst].hi = vhi;
                                }
                                iter_chg = true;
                            }
                        }
                    }
                }
            }
        }
        if (!iter_chg) {
            converged = true;
            break;
        }
    }
    if (!converged) {
        free(is_raw_copy_st);
        free(is_raw_copy_ld);
        free(cands);
        return false;
    }

    /* Publish converged non-trivial scalar ranges to ctx. */
    bool any_tight = false;
    for (uint32_t ci = 0u; ci < ncand; ++ci) {
        if (!cands[ci].ok || cands[ci].full || !cands[ci].has_range) continue;
        int64_t smin = gvn_smin(cands[ci].bits);
        int64_t smax = gvn_smax(cands[ci].bits);
        if (cands[ci].lo <= cands[ci].hi && (cands[ci].lo > smin || cands[ci].hi < smax)) {
            any_tight = true;
            break;
        }
    }
    if (any_tight) {
        GvnRange *ar = (GvnRange *)calloc((size_t)ncand, sizeof(GvnRange));
        if (!ar) abort();
        for (uint32_t ci = 0u; ci < ncand; ++ci) {
            if (!cands[ci].ok || cands[ci].full || !cands[ci].has_range) continue;
            int64_t smin = gvn_smin(cands[ci].bits);
            int64_t smax = gvn_smax(cands[ci].bits);
            if (cands[ci].lo <= cands[ci].hi && (cands[ci].lo > smin || cands[ci].hi < smax)) {
                ar[ci].slo   = cands[ci].lo;
                ar[ci].shi   = cands[ci].hi;
                ar[ci].bits  = (uint8_t)cands[ci].bits;
                ar[ci].valid = true;
            }
        }
        ctx->alloca_val_map   = val_map;
        ctx->alloca_ranges    = ar;
        ctx->alloca_range_cnt = ncand;
    }
    free(is_raw_copy_st);
    free(is_raw_copy_ld);
    free(cands);
    return any_tight;
}

typedef struct {
    PirBlockId blk;
    uint32_t   pos;
    PirInstId  iid;
    PirOperand ptr;
    PirOperand val;
    PirType    ty;
    uint32_t   size;
    uint32_t   align;
    uint8_t    tbaa;
    bool       is_bulk;
} GvnAllocaWrite;

/* Collect single-store (immutable-after-init) fields of non-escaping local allocas.
 * Uses pir_alias_query_mod (including bounded sub-object offset disjointness) so fields
 * like struct discriminants/lengths forward across blocks even when another field of the
 * same struct has dynamic array indexing that prevents full SROA. */
static void gvn_analyze_nonesc_dom_field_stores_with(GvnCtx *ctx, const int32_t *val_map,
                                                     const PirInstId *alloca_id, uint32_t ncand) {
    if (!ctx->target || ctx->fn->blocks.len <= 1u) {
        return;
    }
    const PirFunction *fn = ctx->fn;
    uint32_t nvals = ctx->init_nvals;
    uint8_t ptr_bytes = ctx->target->ptr_bytes;

    bool     *cand_ok = (bool *)malloc((size_t)ncand * sizeof(bool));
    uint32_t *wr_cnt  = (uint32_t *)calloc((size_t)ncand, sizeof(uint32_t));
    if (!cand_ok || !wr_cnt) abort();
    for (uint32_t ci = 0u; ci < ncand; ++ci) cand_ok[ci] = true;

    /* Check non-escape and count writes per candidate. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;

            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nvals) {
                        int32_t ci = val_map[bt->args[k].u.val];
                        if (ci >= 0) cand_ok[ci] = false;
                    }
                }
            }

            if ((ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                (ins->op == PIR_OP_BITCAST && ins->operand_count == 1u &&
                 ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
                 ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                 ins->operands[0].type.u.scalar == PIR_SCALAR_PTR)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci >= 0) cand_ok[ci] = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_LOAD && ins->operand_count == 1u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[0].u.val];
                    if (ci >= 0 && (ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                        cand_ok[ci] = false;
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[0].u.val];
                    if (ci >= 0) cand_ok[ci] = false;
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci >= 0) {
                        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                            cand_ok[ci] = false;
                        } else {
                            wr_cnt[ci]++;
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_CALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(ctx->mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count == 4u) {
                    for (uint32_t k = 2u; k < 4u; ++k) {
                        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                            int32_t ci = val_map[ins->operands[k].u.val];
                            if (ci >= 0) cand_ok[ci] = false;
                        }
                    }
                    if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                        int32_t ci = val_map[ins->operands[1].u.val];
                        if (ci >= 0) {
                            bool ret_used = (ins->results[0] != PIR_INVALID_ID &&
                                             ins->results[0] < nvals &&
                                             ctx->use_counts[ins->results[0]] > 0u);
                            if (ret_used) cand_ok[ci] = false;
                            else wr_cnt[ci]++;
                        }
                    }
                    continue;
                }
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                    ins->operand_count == 4u) {
                    if (ins->operands[3].kind == PIR_OPER_VAL && ins->operands[3].u.val < nvals) {
                        int32_t ci = val_map[ins->operands[3].u.val];
                        if (ci >= 0) cand_ok[ci] = false;
                    }
                    if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                        int32_t ci = val_map[ins->operands[1].u.val];
                        if (ci >= 0) {
                            bool ret_used = (ins->results[0] != PIR_INVALID_ID &&
                                             ins->results[0] < nvals &&
                                             ctx->use_counts[ins->results[0]] > 0u);
                            if (ret_used) cand_ok[ci] = false;
                            else wr_cnt[ci]++;
                        }
                    }
                    continue;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[k].u.val];
                    if (ci >= 0) cand_ok[ci] = false;
                }
            }
        }
    }

    uint32_t total_writes = 0u;
    uint32_t *wr_off = (uint32_t *)calloc((size_t)ncand + 1u, sizeof(uint32_t));
    if (!wr_off) abort();
    for (uint32_t ci = 0u; ci < ncand; ++ci) {
        if (!cand_ok[ci] || wr_cnt[ci] == 0u || wr_cnt[ci] > 256u) {
            cand_ok[ci] = false;
            wr_cnt[ci]  = 0u;
        }
        wr_off[ci] = total_writes;
        total_writes += wr_cnt[ci];
    }
    wr_off[ncand] = total_writes;

    if (total_writes == 0u) {
        free(wr_off); free(wr_cnt); free(cand_ok);
        return;
    }

    GvnAllocaWrite *writes = (GvnAllocaWrite *)calloc((size_t)total_writes, sizeof(GvnAllocaWrite));
    uint32_t *wr_fill = (uint32_t *)calloc((size_t)ncand, sizeof(uint32_t));
    if (!writes || !wr_fill) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                int32_t ci = val_map[ins->operands[1].u.val];
                if (ci >= 0 && cand_ok[ci]) {
                    uint32_t idx = wr_off[ci] + wr_fill[ci]++;
                    writes[idx].blk     = b;
                    writes[idx].pos     = j;
                    writes[idx].iid     = iid;
                    writes[idx].ptr     = ins->operands[1];
                    writes[idx].val     = ins->operands[0];
                    writes[idx].ty      = ins->ty;
                    writes[idx].size    = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                    writes[idx].align   = ins->align;
                    writes[idx].tbaa    = ins->tbaa;
                    writes[idx].is_bulk = (writes[idx].size == 0u);
                }
            } else if (ins->op == PIR_OP_CALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(ctx->mod, ins);
                if ((mk == PIR_STDLIB_MEM_MEMSET || mk == PIR_STDLIB_MEM_MEMCPY ||
                     mk == PIR_STDLIB_MEM_MEMMOVE) && ins->operand_count == 4u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_map[ins->operands[1].u.val];
                    if (ci >= 0 && cand_ok[ci]) {
                        uint32_t idx = wr_off[ci] + wr_fill[ci]++;
                        writes[idx].blk     = b;
                        writes[idx].pos     = j;
                        writes[idx].iid     = iid;
                        writes[idx].is_bulk = true;
                    }
                }
            }
        }
    }

    PIR_VEC(GvnDomFieldStore) found = {NULL, 0u, 0u};
    for (uint32_t ci = 0u; ci < ncand; ++ci) {
        if (!cand_ok[ci]) continue;
        uint32_t wbeg = wr_off[ci];
        uint32_t wend = wr_off[ci + 1u];
        for (uint32_t wi = wbeg; wi < wend; ++wi) {
            const GvnAllocaWrite *s = &writes[wi];
            if (s->is_bulk || s->size == 0u || s->val.kind == PIR_OPER_UNDEF) continue;
            PirPtrInfo spi = pir_alias_decompose(fn, s->ptr, ptr_bytes);
            if (spi.kind != PIR_PTR_ALLOCA || spi.obj_id != alloca_id[ci] || !spi.has_offset) {
                continue;
            }
            bool clobbered = false;
            for (uint32_t wj = wbeg; wj < wend; ++wj) {
                if (wj == wi) continue;
                const GvnAllocaWrite *w = &writes[wj];
                /* Entry block 0 has zero predecessors, so any write in block 0 strictly
                 * before S executes strictly before S and can never re-execute after S. */
                if (w->blk == 0u && (s->blk != 0u || w->pos < s->pos)) {
                    continue;
                }
                if (w->is_bulk) {
                    clobbered = true;
                    break;
                }
                PirPtrInfo wpi = pir_alias_decompose(fn, w->ptr, ptr_bytes);
                if (!gvn_tbaa_disjoint(w->ptr, &wpi, w->size, w->tbaa,
                                       s->ptr, &spi, s->size, s->tbaa) &&
                    pir_alias_query_mod(ctx->mod, fn, w->ptr, w->size, s->ptr, s->size,
                                        ptr_bytes) != PIR_ALIAS_NO) {
                    clobbered = true;
                    break;
                }
            }
            if (!clobbered) {
                GvnDomFieldStore fs;
                fs.alloca_iid = alloca_id[ci];
                fs.offset     = spi.offset;
                fs.size       = s->size;
                fs.align      = s->align;
                fs.ty         = s->ty;
                fs.store_blk  = s->blk;
                fs.store_val  = s->val;
                PIR_VEC_PUSH(&found, fs);
            }
        }
    }

    ctx->dom_field_stores    = found.data;
    ctx->dom_field_store_cnt = found.len;

    free(wr_fill);
    free(writes);
    free(wr_off);
    free(wr_cnt);
    free(cand_ok);
}

/* Single-pass RPO alloca provenance setup shared by local alloca range analysis and
 * non-escaping dominating field-store forwarding. */
static void gvn_analyze_local_allocas(GvnCtx *ctx) {
    if (!ctx->aggressive || ctx->fn->blocks.len == 0u || ctx->init_nvals == 0u) return;
    const PirFunction *fn = ctx->fn;
    uint32_t nvals = ctx->init_nvals;

    uint32_t ncand = 0u;
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[entry->insts.data[j]];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals && ins->imm_u64 > 0u) {
            ncand++;
        }
    }
    if (ncand == 0u) return;

    for (uint32_t ri = 0u; ri < ctx->cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[ctx->cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                 ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) &&
                pir_call_is_returns_twice(ctx->mod, ins)) {
                return;
            }
        }
    }

    int32_t   *val_map   = (int32_t *)malloc((size_t)nvals * sizeof(int32_t));
    PirInstId *alloca_id = (PirInstId *)malloc((size_t)ncand * sizeof(PirInstId));
    if (!val_map || !alloca_id) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_map[v] = -1;

    uint32_t ci_idx = 0u;
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals && ins->imm_u64 > 0u) {
            val_map[ins->results[0]] = (int32_t)ci_idx;
            alloca_id[ci_idx]        = iid;
            ci_idx++;
        }
    }

    /* Single RPO pass propagates provenance across all SSA ptr_add/copy/ptr-bitcast chains. */
    for (uint32_t ri = 0u; ri < ctx->cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[ctx->cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->results[0] == PIR_INVALID_ID || ins->results[0] >= nvals ||
                val_map[ins->results[0]] >= 0) {
                continue;
            }
            bool is_ptr_deriv = (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) ||
                                (ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                                pir_inst_is_ptr_bitcast(ins);
            if (!is_ptr_deriv) continue;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                int32_t ci = val_map[ins->operands[0].u.val];
                if (ci >= 0) {
                    val_map[ins->results[0]] = ci;
                }
            }
        }
    }

    bool took_val_map = gvn_analyze_local_alloca_ranges_with(ctx, val_map, ncand);
    gvn_analyze_nonesc_dom_field_stores_with(ctx, val_map, alloca_id, ncand);

    free(alloca_id);
    if (!took_val_map) free(val_map);
}

static bool gvn_is_fusable_mul_leaf(const PirFunction *fn, const uint32_t *uses,
                                    uint32_t orig_nvals, uint32_t orig_ninsts,
                                    PirBlockId b, PirType ty, PirOperand op,
                                    PirInstId *out_mul_iid) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= orig_nvals) return false;
    PirValueId v = op.u.val;
    if (uses[v] != 1u || fn->values.data[v].def_block != b) return false;
    PirInstId did = fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= orig_ninsts) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op != PIR_OP_MUL || d->operand_count != 2u ||
        !pir_type_eq(d->ty, ty) ||
        d->results[0] != v || d->results[1] != PIR_INVALID_ID ||
        (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    if (out_mul_iid) *out_mul_iid = did;
    return true;
}

typedef struct {
    PirOperand leaves[32];
    PirInstId  inners[32];
    uint32_t   nleaves;
    uint32_t   ninners;
    bool       has_balanced;
    bool       overflow;
} GvnMaddTree;

static bool gvn_is_expandable_add(const PirFunction *fn, const uint32_t *uses,
                                  const uint8_t *visited, uint32_t orig_nvals,
                                  uint32_t orig_ninsts, PirBlockId b, PirType ty,
                                  PirOperand op, PirInstId *out_did) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= orig_nvals) return false;
    PirValueId v = op.u.val;
    if (uses[v] != 1u || fn->values.data[v].def_block != b) return false;
    PirInstId did = fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= orig_ninsts || visited[did]) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op != PIR_OP_ADD || d->operand_count != 2u ||
        !pir_type_eq(d->ty, ty) ||
        d->results[0] != v || d->results[1] != PIR_INVALID_ID ||
        (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    *out_did = did;
    return true;
}

static void gvn_collect_madd_tree_rec(const PirFunction *fn, const uint32_t *uses,
                                      uint8_t *visited, uint32_t orig_nvals,
                                      uint32_t orig_ninsts, PirBlockId b, PirType ty,
                                      PirInstId root_iid, PirInstId iid, GvnMaddTree *st) {
    visited[iid] = 1u;
    if (iid != root_iid) {
        if (st->ninners < 32u) {
            st->inners[st->ninners++] = iid;
        } else {
            st->overflow = true;
            return;
        }
    }
    const PirInst *ins = &fn->insts.data[iid];
    PirInstId ldid = PIR_INVALID_ID, rdid = PIR_INVALID_ID;
    bool lexp = gvn_is_expandable_add(fn, uses, visited, orig_nvals, orig_ninsts,
                                      b, ty, ins->operands[0], &ldid);
    bool rexp = gvn_is_expandable_add(fn, uses, visited, orig_nvals, orig_ninsts,
                                      b, ty, ins->operands[1], &rdid);
    if (lexp && rexp && ldid != rdid) {
        st->has_balanced = true;
    }
    if (lexp) {
        gvn_collect_madd_tree_rec(fn, uses, visited, orig_nvals, orig_ninsts, b, ty, root_iid, ldid, st);
    } else if (st->nleaves < 32u) {
        st->leaves[st->nleaves++] = ins->operands[0];
    } else {
        st->overflow = true;
    }
    if (rexp && !visited[rdid]) {
        gvn_collect_madd_tree_rec(fn, uses, visited, orig_nvals, orig_ninsts, b, ty, root_iid, rdid, st);
    } else if (st->nleaves < 32u) {
        st->leaves[st->nleaves++] = ins->operands[1];
    } else {
        st->overflow = true;
    }
}

/* Linearize balanced integer ADD trees containing >= 3 single-use same-block MUL leaves
 * into a single left-deep multiply-accumulate chain (`umull + umaddl*` / `madd*`) with
 * non-mul leaves (e.g. carries `cc >> 30`) added at the end to keep multiply chains
 * independent and allow shifted-add fusion while cutting live accumulator register pressure. */
static bool gvn_linearize_madd_trees(PirModule *mod, PirFunction *fn, bool has_dbg) {
    uint32_t orig_nvals  = fn->values.len;
    uint32_t orig_ninsts = fn->insts.len;
    if (orig_nvals == 0u || orig_ninsts < 4u) return false;

    uint32_t *uses   = pir_fn_build_use_counts(fn);
    uint8_t *visited = (uint8_t *)calloc(orig_ninsts, 1u);
    if (!uses || !visited) abort();

    bool changed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        uint32_t snap_len = fn->blocks.data[b].insts.len;
        if (snap_len < 4u) continue;
        PirInstId *snap = (PirInstId *)malloc(snap_len * sizeof(PirInstId));
        if (!snap) abort();
        memcpy(snap, fn->blocks.data[b].insts.data, snap_len * sizeof(PirInstId));

        for (uint32_t si = snap_len; si > 0u; --si) {
            PirInstId root_iid = snap[si - 1u];
            if (root_iid >= orig_ninsts || visited[root_iid]) continue;
            const PirInst *rins = &fn->insts.data[root_iid];
            if (rins->op != PIR_OP_ADD || rins->operand_count != 2u ||
                rins->results[0] == PIR_INVALID_ID || rins->results[1] != PIR_INVALID_ID ||
                (rins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
                rins->ty.kind != PIR_TYPE_SCALAR ||
                (rins->ty.u.scalar != PIR_SCALAR_I32 && rins->ty.u.scalar != PIR_SCALAR_I64)) {
                continue;
            }
            PirType ty = rins->ty;
            uint32_t ln = rins->src_line;
            uint32_t lc = rins->loc_idx;

            GvnMaddTree st;
            memset(&st, 0, sizeof(st));
            gvn_collect_madd_tree_rec(fn, uses, visited, orig_nvals, orig_ninsts,
                                      b, ty, root_iid, root_iid, &st);
            if (st.overflow || !st.has_balanced || st.nleaves < 3u) continue;

            PirOperand mul_leaves[32];
            PirInstId  mul_iids[32];
            PirOperand other_leaves[32];
            uint32_t n_mul = 0u, n_other = 0u;
            for (uint32_t k = 0u; k < st.nleaves; ++k) {
                PirInstId mid = PIR_INVALID_ID;
                if (gvn_is_fusable_mul_leaf(fn, uses, orig_nvals, orig_ninsts,
                                            b, ty, st.leaves[k], &mid)) {
                    mul_leaves[n_mul] = st.leaves[k];
                    mul_iids[n_mul]   = mid;
                    n_mul++;
                } else {
                    other_leaves[n_other++] = st.leaves[k];
                }
            }
            if (n_mul < 3u) continue;

            /* Locate root_iid in block b. */
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t root_pos = blk->insts.len;
            for (uint32_t p = 0u; p < blk->insts.len; ++p) {
                if (blk->insts.data[p] == root_iid) {
                    root_pos = p;
                    break;
                }
            }
            if (root_pos >= blk->insts.len) continue;

            /* Neutralize now-dead inner ADD nodes in place BEFORE sinking MUL leaves so no
             * dead earlier ADD can hold a use-before-def reference to a sunk MUL value prior
             * to post-GVN DCE (required for -DPIR_VERIFY_ALL=1). */
            for (uint32_t k = 0u; k < st.ninners; ++k) {
                PirInst *dead = &fn->insts.data[st.inners[k]];
                dead->op            = PIR_OP_CONST;
                dead->flags         = PIR_FLAG_NONE;
                dead->align         = 0u;
                dead->imm_u64       = 0u;
                dead->operand_count = 1u;
                dead->operands[0]   = pir_op_imm_i(0u, false, ty);
            }

            /* Sink the pure single-use MUL leaves directly before root_iid in block b
             * so the seed `umull` and fused `umaddl`s have minimal live range (skip
             * when debug-value records exist so DBG_VALUE ordering stays untouched). */
            if (!has_dbg) {
                uint32_t write_pos = 0u;
                uint32_t sunk_cnt  = 0u;
                PirInstId sunk_order[32];
                for (uint32_t p = 0u; p < root_pos; ++p) {
                    PirInstId cid = blk->insts.data[p];
                    bool is_sunk = false;
                    for (uint32_t mk = 0u; mk < n_mul; ++mk) {
                        if (cid == mul_iids[mk]) {
                            is_sunk = true;
                            break;
                        }
                    }
                    if (is_sunk) {
                        fn->insts.data[cid].flags &= ~(uint32_t)(PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U);
                        sunk_order[sunk_cnt++] = cid;
                    } else {
                        blk->insts.data[write_pos++] = cid;
                    }
                }
                for (uint32_t sk = 0u; sk < sunk_cnt; ++sk) {
                    blk->insts.data[write_pos++] = sunk_order[sk];
                }
            }

            PirOperand seq[32];
            uint32_t total = 0u;
            for (uint32_t k = 0u; k < n_mul; ++k)   seq[total++] = mul_leaves[k];
            for (uint32_t k = 0u; k < n_other; ++k) seq[total++] = other_leaves[k];

            PirOperand acc = seq[0];
            for (uint32_t k = 1u; k + 1u < total; ++k) {
                PirValueId nv = pir_fn_new_val(mod, fn, "macc", ty, b, PIR_INVALID_ID, 0u);
                PirInst ai = pir_make_inst(PIR_OP_ADD, ty, ln, lc);
                ai.flags         = PIR_FLAG_NONE;
                ai.operand_count = 2u;
                ai.operands      = pir_alloc_ops(mod, 2u);
                ai.operands[0]   = acc;
                ai.operands[1]   = seq[k];
                ai.results[0]    = nv;
                pir_block_insert_inst_at(fn, b, root_pos++, ai);
                acc = pir_op_val(nv, ty);
            }
            PirInst *root = &fn->insts.data[root_iid];
            root->flags       = PIR_FLAG_NONE;
            root->operands[0] = acc;
            root->operands[1] = seq[total - 1u];
            changed = true;
        }
        free(snap);
    }

    free(visited);
    free(uses);
    return changed;
}

static bool gvn_is_stdlib_nocapture_call(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0 ||
        !ins->operands[0].u.sym.name) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *callee = &mod->funcs.data[fi];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || !callee->name ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    const char *nm = callee->name;
    return strcmp(nm, "strlen") == 0 || strcmp(nm, "strnlen") == 0 ||
           strcmp(nm, "strcmp") == 0 || strcmp(nm, "strncmp") == 0 ||
           strcmp(nm, "bcmp") == 0;
}

static bool gvn_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                       uint32_t param_idx, uint32_t depth);

static bool gvn_call_arg_nocapture(const PirModule *mod, const PirInst *ins,
                                   uint32_t arg_op_idx, bool ret_unused, uint32_t depth) {
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk == PIR_STDLIB_MEM_MEMCMP) {
        return arg_op_idx == 1u || arg_op_idx == 2u;
    }
    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
        if (arg_op_idx == 2u) return true;
        return arg_op_idx == 1u && ret_unused;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET) {
        return arg_op_idx == 1u && ret_unused;
    }
    if (gvn_is_stdlib_nocapture_call(mod, ins)) {
        return true;
    }
    if (ins->sig_id != PIR_INVALID_ID || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *sub = &mod->funcs.data[fi];
    if ((sub->attrs & PIR_FATTR_READONLY) != 0u &&
        (ret_unused || pir_fn_ret_count(sub) == 0u)) {
        return true;
    }
    if (arg_op_idx == 0u) return false;
    return gvn_callee_param_nocapture(mod, sub, arg_op_idx - 1u, depth);
}

static bool gvn_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                       uint32_t param_idx, uint32_t depth) {
    if (!mod || !callee || depth >= 2u) return false;
    if (!callee->is_defined || callee->is_weak_extern || callee->linkage == PIR_LINK_WEAK ||
        callee->naked_asm != NULL || callee->is_variadic ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    if (callee->blocks.len == 0u || callee->insts.len > 1024u || callee->values.len == 0u) {
        return false;
    }
    if (param_idx >= callee->param_count) return false;
    if (callee->params[param_idx].abi_kind != PIR_PARAM_NORMAL ||
        callee->params[param_idx].type.kind != PIR_TYPE_SCALAR ||
        callee->params[param_idx].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    PirValueId pv = callee->params[param_idx].val_id;
    if (pv == PIR_INVALID_ID || pv >= callee->values.len) return false;

    uint32_t nvals = callee->values.len;
    uint8_t stack_taint[256];
    uint8_t *taint = (nvals <= 256u) ? stack_taint : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!taint) abort();
    if (nvals <= 256u) memset(stack_taint, 0, nvals);
    taint[pv] = 1u;

    bool chg = true;
    for (uint32_t it = 0u; it < 12u && chg; ++it) {
        chg = false;
        for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
            const PirBlock *blk = &callee->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    !taint[ins->results[0]]) {
                    if (((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD) &&
                         ins->operand_count >= 1u) ||
                        pir_inst_is_ptr_bitcast(ins)) {
                        if (ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    } else if (ins->op == PIR_OP_CALL) {
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                             mk == PIR_STDLIB_MEM_MEMSET) &&
                            ins->operand_count >= 2u &&
                            ins->operands[1].kind == PIR_OPER_VAL &&
                            ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= callee->blocks.len) continue;
                    const PirBlock *tb = &callee->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < nvals && taint[bt->args[ai].u.val]) {
                            if (ai < tb->params.len && tb->params.data[ai] < nvals &&
                                !taint[tb->params.data[ai]]) {
                                taint[tb->params.data[ai]] = 1u;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (chg) {
        if (taint != stack_taint) free(taint);
        return false;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < callee->blocks.len && ok; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_LOAD) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(callee, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(callee, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                    continue;
                }
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                    mk == PIR_STDLIB_MEM_MEMSET) {
                    if (ins->operand_count >= 4u &&
                        ins->operands[3].kind == PIR_OPER_VAL &&
                        ins->operands[3].u.val < nvals && taint[ins->operands[3].u.val]) {
                        ok = false;
                    }
                    if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count >= 3u &&
                        ins->operands[2].kind == PIR_OPER_VAL &&
                        ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val]) {
                        ok = false;
                    }
                    continue;
                }
                for (uint32_t k = 1u; k < ins->operand_count && ok; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                        if (!gvn_call_arg_nocapture(mod, ins, k, false, depth + 1u)) {
                            ok = false;
                        }
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (taint != stack_taint) free(taint);
    return ok;
}

static bool gvn_nocapture_call_filter(const PirModule *mod, const PirFunction *fn,
                                      PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                      const PirInst *ins, const PirInstId *root_alloca,
                                      const uint32_t *use_count, bool *non_esc, void *user) {
    (void)bid;
    (void)inst_pos;
    (void)iid;
    (void)user;
    if (ins->op != PIR_OP_CALL) return false;
    uint32_t nvals = fn->values.len;
    bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                       (ins->results[0] < nvals && use_count[ins->results[0]] == 0u));
    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->operands[0].u.val < nvals) {
        PirInstId a0 = root_alloca[ins->operands[0].u.val];
        if (a0 != PIR_INVALID_ID) non_esc[a0] = false;
    }
    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
        PirInstId a = root_alloca[ins->operands[k].u.val];
        if (a == PIR_INVALID_ID || !non_esc[a]) continue;
        if (!gvn_call_arg_nocapture(mod, ins, k, ret_unused, 0u)) {
            non_esc[a] = false;
        }
    }
    return true;
}

/* =========================================================================
 * Darwin AArch64 sin/cos & sinf/cosf -> __sincos_stret / __sincosf_stret
 * =========================================================================
 * On macOS ARM64 (verified against clang -arch arm64 -O2), libSystem provides:
 *   struct { double s, c; } __sincos_stret(double x);  // d0=x -> (d0=sin, d1=cos)
 *   struct { float  s, c; } __sincosf_stret(float x);  // s0=x -> (s0=sin, s1=cos)
 * In LIR (post-CABI), a 2-result cc "c" extern call returning (f64, f64) or (f32, f32)
 * maps directly to (d0, d1) / (s0, s1) in arm64_isel.c and passes LIR verification
 * (abi_max_multi_ret_regs == 4). */

typedef enum {
    GVN_TRIG_NONE = 0,
    GVN_TRIG_SIN64,
    GVN_TRIG_COS64,
    GVN_TRIG_SIN32,
    GVN_TRIG_COS32
} GvnTrigKind;

static GvnTrigKind gvn_classify_trig_call(const PirModule *mod, const PirInst *ins) {
    if (ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->operand_count != 2u || ins->unwind_lpad_id != 0u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        ins->result_count > 1u) {
        return GVN_TRIG_NONE;
    }
    if (ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        ins->operands[0].u.sym.offset != 0 || ins->operands[0].u.sym.id >= mod->funcs.len) {
        return GVN_TRIG_NONE;
    }
    const PirFunction *callee = &mod->funcs.data[ins->operands[0].u.sym.id];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
        callee->param_count != 1u || callee->params[0].abi_kind != PIR_PARAM_NORMAL ||
        pir_fn_ret_count(callee) != 1u || !callee->name) {
        return GVN_TRIG_NONE;
    }
    PirType f64_ty = pir_type_scalar(PIR_SCALAR_F64);
    PirType f32_ty = pir_type_scalar(PIR_SCALAR_F32);
    if (pir_type_eq(callee->ret_type, f64_ty) && pir_type_eq(callee->params[0].type, f64_ty)) {
        if (strcmp(callee->name, "sin") == 0) return GVN_TRIG_SIN64;
        if (strcmp(callee->name, "cos") == 0) return GVN_TRIG_COS64;
    } else if (pir_type_eq(callee->ret_type, f32_ty) && pir_type_eq(callee->params[0].type, f32_ty)) {
        if (strcmp(callee->name, "sinf") == 0) return GVN_TRIG_SIN32;
        if (strcmp(callee->name, "cosf") == 0) return GVN_TRIG_COS32;
    }
    return GVN_TRIG_NONE;
}

static bool gvn_inst_blocks_sincos_fusion(const PirModule *mod, const PirFunction *fn,
                                          const PirInst *ins) {
    if (pir_inst_is_dbg(ins)) return false;
    if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_TRAP_IF ||
        (ins->flags & PIR_FLAG_VOLATILE) != 0u) {
        return true;
    }
    if (ins->op == PIR_OP_CALL) {
        if (gvn_classify_trig_call(mod, ins) != GVN_TRIG_NONE) return false;
        if (ins->sig_id == PIR_INVALID_ID && ins->unwind_lpad_id == 0u &&
            ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
            ins->operands[0].u.sym.offset == 0 && ins->operands[0].u.sym.id < mod->funcs.len) {
            const PirFunction *c = &mod->funcs.data[ins->operands[0].u.sym.id];
            if (!c->is_defined && !c->is_weak_extern && c->cc == PIR_CC_C && c->name &&
                (strcmp(c->name, "__sincos_stret") == 0 ||
                 strcmp(c->name, "__sincosf_stret") == 0)) {
                return false;
            }
        }
        return true;
    }
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    return (eff & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u;
}

static PirFuncId gvn_ensure_darwin_sincos_decl(PirModule *mod, bool is_f32) {
    const char *name = is_f32 ? "__sincosf_stret" : "__sincos_stret";
    PirType fty = pir_type_scalar(is_f32 ? PIR_SCALAR_F32 : PIR_SCALAR_F64);

    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (mod->globals.data[i].name && strcmp(mod->globals.data[i].name, name) == 0) {
            return PIR_INVALID_ID;
        }
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        if (mod->aliases.data[i].name && strcmp(mod->aliases.data[i].name, name) == 0) {
            return PIR_INVALID_ID;
        }
    }
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        if (mod->agg_types.data[i].name && strcmp(mod->agg_types.data[i].name, name) == 0) {
            return PIR_INVALID_ID;
        }
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        if (mod->sigs.data[i].name && strcmp(mod->sigs.data[i].name, name) == 0) {
            return PIR_INVALID_ID;
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->name || strcmp(f->name, name) != 0) continue;
        if (!f->is_defined && !f->is_weak_extern && f->cc == PIR_CC_C &&
            !f->is_variadic && f->cabi_ret.kind == PIR_CABI_RET_NONE &&
            f->param_count == 1u && f->params[0].abi_kind == PIR_PARAM_NORMAL &&
            pir_type_eq(f->params[0].type, fty) &&
            pir_fn_ret_count(f) == 2u &&
            pir_type_eq(pir_fn_ret_type(f, 0u), fty) &&
            pir_type_eq(pir_fn_ret_type(f, 1u), fty)) {
            return fi;
        }
        return PIR_INVALID_ID;
    }

    PirFunction nf;
    memset(&nf, 0, sizeof(nf));
    nf.name        = pir_arena_strdup(&mod->arena, name);
    nf.linkage     = PIR_LINK_EXTERN;
    nf.cc          = PIR_CC_C;
    nf.attrs       = PIR_FATTR_NOUNWIND;
    nf.param_count = 1u;
    nf.params      = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, 1u);
    nf.params[0].type     = fty;
    nf.params[0].abi_type = pir_type_scalar(PIR_SCALAR_VOID);
    nf.params[0].val_id   = PIR_INVALID_ID;
    PirType rts[2] = { fty, fty };
    pir_set_ret_types(mod, &nf.ret_type, &nf.ret_types, &nf.ret_count, rts, 2u);
    nf.is_defined = false;
    nf.dbg_id     = PIR_INVALID_ID;
    PirFuncId id  = mod->funcs.len;
    PIR_VEC_PUSH(&mod->funcs, nf);
    return id;
}

static bool gvn_sincos_path_clear(const PirModule *mod, const PirFunction *fn,
                                  const PirCfg *cfg,
                                  PirBlockId b1, uint32_t pos1,
                                  PirBlockId b2, uint32_t pos2) {
    if (b1 == b2) {
        if (pos1 >= pos2) return false;
        const PirBlock *blk = &fn->blocks.data[b1];
        for (uint32_t k = pos1 + 1u; k < pos2; ++k) {
            if (gvn_inst_blocks_sincos_fusion(mod, fn, &fn->insts.data[blk->insts.data[k]])) {
                return false;
            }
        }
        return true;
    }
    const PirBlock *blk1 = &fn->blocks.data[b1];
    for (uint32_t k = pos1 + 1u; k < blk1->insts.len; ++k) {
        if (gvn_inst_blocks_sincos_fusion(mod, fn, &fn->insts.data[blk1->insts.data[k]])) {
            return false;
        }
    }
    const PirBlock *blk2 = &fn->blocks.data[b2];
    for (uint32_t k = 0u; k < pos2; ++k) {
        if (gvn_inst_blocks_sincos_fusion(mod, fn, &fn->insts.data[blk2->insts.data[k]])) {
            return false;
        }
    }
    /* Bounded backward BFS from preds[b2] stopping at b1. */
    enum { GVN_SC_BFS_CAP = 16u };
    PirBlockId wl[GVN_SC_BFS_CAP];
    uint32_t wh = 0u, wl_len = 0u;
    const PirBlockIdVec *p2 = &cfg->preds[b2];
    for (uint32_t pi = 0u; pi < p2->len; ++pi) {
        PirBlockId p = p2->data[pi];
        if (p >= cfg->num_blocks || !cfg->reachable[p] || p == b1) continue;
        bool seen = false;
        for (uint32_t s = 0u; s < wl_len; ++s) {
            if (wl[s] == p) { seen = true; break; }
        }
        if (seen) continue;
        if (wl_len >= GVN_SC_BFS_CAP) return false;
        wl[wl_len++] = p;
    }
    while (wh < wl_len) {
        PirBlockId w = wl[wh++];
        if (w == b2) return false;
        const PirBlock *wb = &fn->blocks.data[w];
        for (uint32_t k = 0u; k < wb->insts.len; ++k) {
            if (gvn_inst_blocks_sincos_fusion(mod, fn, &fn->insts.data[wb->insts.data[k]])) {
                return false;
            }
        }
        const PirBlockIdVec *wp = &cfg->preds[w];
        for (uint32_t pi = 0u; pi < wp->len; ++pi) {
            PirBlockId pp = wp->data[pi];
            if (pp >= cfg->num_blocks || !cfg->reachable[pp] || pp == b1) continue;
            bool seen = false;
            for (uint32_t s = 0u; s < wl_len; ++s) {
                if (wl[s] == pp) { seen = true; break; }
            }
            if (seen) continue;
            if (wl_len >= GVN_SC_BFS_CAP) return false;
            wl[wl_len++] = pp;
        }
    }
    return true;
}

static bool gvn_fuse_darwin_sincos(PirModule *mod, PirFunction **fn_io,
                                   const PirTargetSpec *target,
                                   const PirCfg *cfg, const PirDom *dom) {
    if (!mod || !fn_io || !*fn_io || !target ||
        target->os != PIR_OS_MACOS || target->arch != PIR_ARCH_ARM64) {
        return false;
    }
    PirFunction *fn = *fn_io;
    bool fn_in_mod = (mod->funcs.data != NULL &&
                      fn >= mod->funcs.data &&
                      fn < mod->funcs.data + mod->funcs.len);
    uint32_t fn_idx = fn_in_mod ? (uint32_t)(fn - mod->funcs.data) : PIR_INVALID_ID;

    typedef struct {
        PirBlockId  blk;
        uint32_t    pos;
        PirInstId   iid;
        GvnTrigKind kind;
        PirOperand  arg;
        bool        fused;
    } TrigCall;

    uint32_t nsin64 = 0u, ncos64 = 0u, nsin32 = 0u, ncos32 = 0u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            GvnTrigKind k = gvn_classify_trig_call(mod, &fn->insts.data[blk->insts.data[j]]);
            if (k == GVN_TRIG_SIN64)      nsin64++;
            else if (k == GVN_TRIG_COS64) ncos64++;
            else if (k == GVN_TRIG_SIN32) nsin32++;
            else if (k == GVN_TRIG_COS32) ncos32++;
        }
    }
    bool want64 = (nsin64 > 0u && ncos64 > 0u);
    bool want32 = (nsin32 > 0u && ncos32 > 0u);
    if (!want64 && !want32) return false;

    uint32_t total = (want64 ? (nsin64 + ncos64) : 0u) + (want32 ? (nsin32 + ncos32) : 0u);
    TrigCall *calls = (TrigCall *)calloc(total, sizeof(TrigCall));
    if (!calls) abort();
    uint32_t nc = 0u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            GvnTrigKind k = gvn_classify_trig_call(mod, ins);
            if (k == GVN_TRIG_NONE) continue;
            if (!want64 && (k == GVN_TRIG_SIN64 || k == GVN_TRIG_COS64)) continue;
            if (!want32 && (k == GVN_TRIG_SIN32 || k == GVN_TRIG_COS32)) continue;
            PirOperand a = ins->operands[1];
            pir_op_strip_call_meta(&a);
            if (a.kind != PIR_OPER_VAL && a.kind != PIR_OPER_IMM_FLOAT) continue;
            calls[nc].blk   = (PirBlockId)b;
            calls[nc].pos   = j;
            calls[nc].iid   = iid;
            calls[nc].kind  = k;
            calls[nc].arg   = a;
            calls[nc].fused = false;
            nc++;
        }
    }

    uint32_t *ldepth = NULL;
    if (pir_cfg_has_backedge(cfg)) {
        PirLoopInfo li;
        pir_loops_build(&li, cfg, dom);
        if (li.loops.len > 0u) {
            ldepth = (uint32_t *)calloc(fn->blocks.len, sizeof(uint32_t));
            if (!ldepth) abort();
            for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
                const PirLoop *lp = &li.loops.data[lx];
                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId lb = lp->blocks.data[bi];
                    if (lb < fn->blocks.len) ldepth[lb]++;
                }
            }
        }
        pir_loops_destroy(&li);
    }

    PirFuncId sc64_id = PIR_INVALID_ID;
    PirFuncId sc32_id = PIR_INVALID_ID;
    bool tried64 = false, tried32 = false;
    bool changed = false;

    for (uint32_t i = 0u; i < nc; ++i) {
        if (calls[i].fused) continue;
        GvnTrigKind mate = (calls[i].kind == GVN_TRIG_SIN64) ? GVN_TRIG_COS64
                         : (calls[i].kind == GVN_TRIG_COS64) ? GVN_TRIG_SIN64
                         : (calls[i].kind == GVN_TRIG_SIN32) ? GVN_TRIG_COS32
                                                             : GVN_TRIG_SIN32;
        bool is_f32 = (calls[i].kind == GVN_TRIG_SIN32 || calls[i].kind == GVN_TRIG_COS32);

        /* Find the closest mate dominated by calls[i] (preferring same-block). */
        uint32_t best_m = UINT32_MAX;
        for (uint32_t pass = 0u; pass < 2u && best_m == UINT32_MAX; ++pass) {
            for (uint32_t m = 0u; m < nc; ++m) {
                if (m == i || calls[m].fused || calls[m].kind != mate) continue;
                if (!pir_operand_eq_exact(calls[i].arg, calls[m].arg)) continue;
                bool same_b = (calls[i].blk == calls[m].blk);
                if (pass == 0u && !same_b) continue;
                if (pass == 1u && same_b) continue;
                if (same_b) {
                    if (calls[i].pos >= calls[m].pos) continue;
                } else {
                    if (!pir_dom_dominates(dom, calls[i].blk, calls[m].blk)) continue;
                    if (ldepth && ldepth[calls[i].blk] > ldepth[calls[m].blk]) continue;
                }
                if (!gvn_sincos_path_clear(mod, fn, cfg,
                                           calls[i].blk, calls[i].pos,
                                           calls[m].blk, calls[m].pos)) {
                    continue;
                }
                best_m = m;
                break;
            }
        }
        if (best_m == UINT32_MAX) continue;

        PirFuncId sc_id = PIR_INVALID_ID;
        if (is_f32) {
            if (!tried32) {
                sc32_id = gvn_ensure_darwin_sincos_decl(mod, true);
                if (fn_in_mod) { fn = &mod->funcs.data[fn_idx]; *fn_io = fn; }
                tried32 = true;
            }
            sc_id = sc32_id;
        } else {
            if (!tried64) {
                sc64_id = gvn_ensure_darwin_sincos_decl(mod, false);
                if (fn_in_mod) { fn = &mod->funcs.data[fn_idx]; *fn_io = fn; }
                tried64 = true;
            }
            sc_id = sc64_id;
        }
        if (sc_id == PIR_INVALID_ID) continue;

        PirType fty = pir_type_scalar(is_f32 ? PIR_SCALAR_F32 : PIR_SCALAR_F64);
        PirInstId iid1 = calls[i].iid;
        PirInstId iid2 = calls[best_m].iid;
        PirBlockId b1  = calls[i].blk;
        bool first_is_sin = (calls[i].kind == GVN_TRIG_SIN64 || calls[i].kind == GVN_TRIG_SIN32);

        PirValueId paired_v = PIR_INVALID_ID;
        if (first_is_sin) {
            PirValueId cos_v = pir_fn_new_val(mod, fn, "sc_c", fty, b1, iid1, 1u);
            PirInst *c1 = &fn->insts.data[iid1];
            c1->ty           = fty;
            c1->flags        = PIR_FLAG_NONE;
            c1->sig_id       = PIR_INVALID_ID;
            c1->result_count = 0u;
            c1->results[1]   = cos_v;
            c1->operands[0]  = pir_op_sym_func(mod->funcs.data[sc_id].name, sc_id);
            pir_op_strip_call_meta(&c1->operands[1]);
            c1->operands[1].type = fty;
            paired_v = cos_v;
        } else {
            PirValueId orig_cos_v = fn->insts.data[iid1].results[0];
            PirValueId sin_v = pir_fn_new_val(mod, fn, "sc_s", fty, b1, iid1, 0u);
            PirInst *c1 = &fn->insts.data[iid1];
            c1->ty           = fty;
            c1->flags        = PIR_FLAG_NONE;
            c1->sig_id       = PIR_INVALID_ID;
            c1->result_count = 0u;
            c1->results[0]   = sin_v;
            c1->results[1]   = orig_cos_v;
            fn->values.data[orig_cos_v].param_index = 1u;
            c1->operands[0]  = pir_op_sym_func(mod->funcs.data[sc_id].name, sc_id);
            pir_op_strip_call_meta(&c1->operands[1]);
            c1->operands[1].type = fty;
            paired_v = sin_v;
        }

        PirInst *c2 = &fn->insts.data[iid2];
        c2->op             = PIR_OP_COPY;
        c2->ty             = fty;
        c2->flags          = PIR_FLAG_NONE;
        c2->sig_id         = PIR_INVALID_ID;
        c2->unwind_lpad_id = 0u;
        c2->align          = 0u;
        c2->imm_u64        = 0u;
        c2->result_count   = 0u;
        c2->results[1]     = PIR_INVALID_ID;
        c2->operand_count  = 1u;
        c2->operands       = pir_alloc_ops(mod, 1u);
        c2->operands[0]    = pir_op_val(paired_v, fty);

        calls[i].fused      = true;
        calls[best_m].fused = true;
        changed = true;
    }

    free(ldepth);
    free(calls);
    return changed;
}

bool pir_opt_gvn_full(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                      bool aggressive, bool o3, bool lower_divrem, bool reassoc_ptr64) {
    if (fn->blocks.len == 0u || fn->values.len == 0u) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint32_t nvals = fn->values.len;
    bool need_non_addr = (aggressive && target &&
                          (target->ptr_bytes <= 4u || (target->ptr_bytes == 8u && reassoc_ptr64)));
    uint32_t *blk_ldepth = NULL;
    if (reassoc_ptr64 && aggressive && target && target->ptr_bytes == 8u && pir_cfg_has_backedge(&cfg)) {
        PirLoopInfo li;
        pir_loops_build(&li, &cfg, &dom);
        if (li.loops.len > 0u) {
            blk_ldepth = (uint32_t *)calloc(fn->blocks.len, sizeof(uint32_t));
            if (!blk_ldepth) abort();
            for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
                const PirLoop *lp = &li.loops.data[lx];
                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId lb = lp->blocks.data[bi];
                    if (lb < fn->blocks.len) blk_ldepth[lb]++;
                }
            }
        }
        pir_loops_destroy(&li);
    }
    PirValueId *alias    = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    ConstVal *consts     = (ConstVal *)calloc(nvals, sizeof(ConstVal));
    GvnRange *ranges     = aggressive ? (GvnRange *)calloc(nvals, sizeof(GvnRange)) : NULL;
    bool *nonnull        = aggressive ? (bool *)calloc(nvals, sizeof(bool)) : NULL;
    bool *non_addr       = need_non_addr ? (bool *)calloc(nvals, sizeof(bool)) : NULL;
    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    if (!alias || !consts || (aggressive && (!ranges || !nonnull)) || (need_non_addr && !non_addr)) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    /* Mark values used outside pointer-offset addressing (used by try_reassoc_ptr_add). */
    if (need_non_addr) {
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    gvn_mark_ops_used(non_addr, nvals, bt->args, bt->arg_count);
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
    }

    bool has_dbg = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_dbg; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (fn->insts.data[blk->insts.data[j]].op == PIR_OP_DBG_VALUE) {
                has_dbg = true;
                break;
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
    ctx.ranges = ranges;
    ctx.nonnull = nonnull;
    ctx.nvals  = nvals;
    ctx.val_non_addr_use = non_addr;
    ctx.use_counts       = use_counts;
    ctx.blk_ldepth       = blk_ldepth;
    ctx.init_nvals       = nvals;
    ctx.aggressive       = aggressive;
    ctx.o3               = o3;
    ctx.lower_divrem     = lower_divrem;
    ctx.reassoc_ptr64    = reassoc_ptr64;
    ctx.has_dbg          = has_dbg;

    if (aggressive) {
        bool has_any_alloca = false;
        for (uint32_t b = 0u; b < fn->blocks.len && !has_any_alloca; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirOpcode aop = fn->insts.data[blk->insts.data[j]].op;
                if (aop == PIR_OP_ALLOCA_PTR || aop == PIR_OP_ALLOCA_DYN) {
                    has_any_alloca = true;
                    break;
                }
            }
        }
        if (has_any_alloca) {
            ctx.non_cap     = pir_fn_find_nonescaping_allocas(mod, fn, true,
                                                              gvn_nocapture_call_filter,
                                                              NULL, NULL);
            ctx.non_cap_cap = fn->insts.len;
        }
        gvn_analyze_local_allocas(&ctx);
        if (target && fn->blocks.len > 1u) {
            gvn_build_blk_mem_summary(&ctx);
        }
    }

    gvn_walk_dom_tree(&ctx, 0u);

    /* Rewrite all remaining uses across all blocks (including branch target args). */
    if (ctx.changed) {
        pir_fn_apply_val_alias(fn, ctx.alias, ctx.nvals);
    }

    bool changed = ctx.changed;
    if (aggressive && gvn_cse_fast_fdiv(mod, fn)) {
        changed = true;
    }
    if (aggressive && target && target->arch == PIR_ARCH_ARM64 &&
        gvn_linearize_madd_trees(mod, fn, has_dbg)) {
        changed = true;
    }
    if (gvn_strip_dead_zext_trunc(fn, &cfg)) {
        changed = true;
    }
    if (aggressive && target && target->os == PIR_OS_MACOS && target->arch == PIR_ARCH_ARM64 &&
        gvn_fuse_darwin_sincos(mod, &fn, target, &cfg, &dom)) {
        changed = true;
    }
    PIR_VEC_FREE(&ctx.blk_store_iids);
    free(ctx.blk_store_cnt);
    free(ctx.blk_store_off);
    free(ctx.blk_has_mem_barrier);
    PIR_VEC_FREE(&ctx.mem_store_undo);
    PIR_VEC_FREE(&ctx.mem_load_undo);
    PIR_VEC_FREE(&ctx.mem_stores);
    PIR_VEC_FREE(&ctx.mem_loads);
    free(ctx.dom_field_stores);
    free(ctx.alloca_ranges);
    free(ctx.alloca_val_map);
    free(ctx.non_cap);
    free(ctx.blk_ldepth);
    free(ctx.use_counts);
    free(ctx.val_non_addr_use);
    free(ctx.buckets);
    PIR_VEC_FREE(&ctx.table);
    PIR_VEC_FREE(&ctx.range_undo);
    PIR_VEC_FREE(&ctx.sym_diffs);
    PIR_VEC_FREE(&ctx.sym_rels);
    PIR_VEC_FREE(&ctx.nonnull_undo);
    free(ctx.nonnull);
    free(ctx.ranges);
    free(ctx.consts);
    free(ctx.alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}

bool pir_opt_gvn_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                    bool aggressive, bool o3, bool lower_divrem) {
    return pir_opt_gvn_full(mod, fn, target, aggressive, o3, lower_divrem, false);
}

void pir_opt_gvn(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive) {
    (void)pir_opt_gvn_full(mod, fn, target, aggressive, false, true, false);
}

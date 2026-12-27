/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_ANALYSIS_ALIAS_H
#define PIR_ANALYSIS_ALIAS_H

#include <stdbool.h>
#include <stdint.h>

#include "ir/ir.h"

typedef enum {
    PIR_ALIAS_NO = 0,
    PIR_ALIAS_MAY,
    PIR_ALIAS_MUST
} PirAliasResult;

typedef enum {
    PIR_PTR_UNKNOWN = 0,
    PIR_PTR_ALLOCA,
    PIR_PTR_GLOBAL,
    PIR_PTR_PARAM_NOALIAS,
    PIR_PTR_PARAM
} PirPtrBaseKind;

typedef struct {
    PirPtrBaseKind kind;
    uint32_t       obj_id;     /* InstId for alloca, ParamIdx for param */
    const char    *global_name;/* Symbol name for global */
    int64_t        offset;     /* Constant byte offset (sum of constant ptr_add steps) */
    int64_t        min_offset; /* Lower bound on byte offset (exact int64_t sum) */
    int64_t        max_offset; /* Upper bound on byte offset (exact int64_t sum) */
    uint64_t       stride;     /* GCD of variable step multipliers when !has_offset (0/1 = unknown) */
    bool           has_offset; /* True if offset is statically known */
    bool           has_min_offset; /* True if min_offset is statically known */
    bool           has_max_offset; /* True if max_offset is statically known */
    bool           all_inbounds;
    bool           stride_no_wrap; /* True if all variable steps are provably non-wrapping in 64-bit */
} PirPtrInfo;

typedef enum {
    PIR_BASE_UNKNOWN = 0,
    PIR_BASE_SAME,
    PIR_BASE_DISJOINT
} PirBaseRelation;

PirPtrInfo      pir_alias_decompose(const PirFunction *fn, PirOperand op, uint8_t ptr_bytes);
PirBaseRelation pir_alias_compare_bases(const PirModule *mod,
                                        const PirPtrInfo *a,
                                        const PirPtrInfo *b);
PirAliasResult pir_alias_query_info(const PirModule *mod,
                                    const PirPtrInfo *a, uint32_t sz1,
                                    const PirPtrInfo *b, uint32_t sz2,
                                    uint8_t ptr_bytes);
PirAliasResult pir_alias_query_mod(const PirModule *mod, const PirFunction *fn,
                                   PirOperand p1, uint32_t sz1,
                                   PirOperand p2, uint32_t sz2,
                                   uint8_t ptr_bytes);

static inline PirAliasResult pir_alias_query_cached(const PirModule *mod,
                                                    PirOperand p1, const PirPtrInfo *a, uint32_t sz1,
                                                    PirOperand p2, const PirPtrInfo *b, uint32_t sz2,
                                                    uint8_t ptr_bytes) {
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return (sz1 == sz2) ? PIR_ALIAS_MUST : PIR_ALIAS_MAY;
    }
    return pir_alias_query_info(mod, a, sz1, b, sz2, ptr_bytes);
}

/* Lightweight sound TBAA class tags on PIR_OP_LOAD / PIR_OP_STORE (0 = aliases-all).
 * Encoding in uint8_t:
 *   bits 0..2: scalar class (0 = ANY, 1..6 = scalar/pointer class)
 *   bits 3..7: struct-type bucket (0 = bare scalar/ptr, 1..31 = flat non-aliased struct type)
 * Bare scalar/ptr tags keep values 1..6 for 100% backward compatibility. */
enum {
    PIR_TBAA_ANY          = 0u, /* char, void*, union, bitfield, untagged PIR, -fno-strict-aliasing */
    PIR_TBAA_I16          = 1u, /* 16-bit integer (short / unsigned short) */
    PIR_TBAA_I32          = 2u, /* 32-bit integer (int / unsigned int / enum) */
    PIR_TBAA_I64          = 3u, /* 64-bit integer (long / long long) */
    PIR_TBAA_F32          = 4u, /* 32-bit IEEE float */
    PIR_TBAA_F64          = 5u, /* 64-bit IEEE double */
    PIR_TBAA_PTR          = 6u, /* C pointer (T *) */
    PIR_TBAA_SCALAR_MASK  = 7u,
    PIR_TBAA_STRUCT_SHIFT = 3u,
    PIR_TBAA_STRUCT_MAX   = 31u
};

/* Conservative strict-aliasing check: allows char/union (0) and same-width int/float
 * bit-punning (i32<->f32, i64<->f64) to remain MayAlias for real-world C safety while
 * cleanly disambiguating pointers vs integers, distinct integer/float widths, and
 * distinct safe struct buckets (while keeping bare scalar/ptr bucket 0 MayAlias with
 * matching-scalar-class struct fields). */
static inline bool pir_tbaa_noalias(uint8_t a, uint8_t b) {
    if (a == PIR_TBAA_ANY || b == PIR_TBAA_ANY || a == b) return false;
    uint8_t ca = (uint8_t)(a & PIR_TBAA_SCALAR_MASK);
    uint8_t cb = (uint8_t)(b & PIR_TBAA_SCALAR_MASK);
    uint8_t sa = (uint8_t)(a >> PIR_TBAA_STRUCT_SHIFT);
    uint8_t sb = (uint8_t)(b >> PIR_TBAA_STRUCT_SHIFT);
    if (ca != 0u && cb != 0u && ca != cb) {
        bool same_width_int_fp =
            (ca == PIR_TBAA_I32 && cb == PIR_TBAA_F32) ||
            (ca == PIR_TBAA_F32 && cb == PIR_TBAA_I32) ||
            (ca == PIR_TBAA_I64 && cb == PIR_TBAA_F64) ||
            (ca == PIR_TBAA_F64 && cb == PIR_TBAA_I64);
        if (!same_width_int_fp) {
            return true;
        }
    }
    if (sa != 0u && sb != 0u && sa != sb) {
        return true;
    }
    return false;
}

#endif /* PIR_ANALYSIS_ALIAS_H */

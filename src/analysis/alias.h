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
PirAliasResult pir_alias_query_mod(const PirModule *mod, const PirFunction *fn,
                                   PirOperand p1, uint32_t sz1,
                                   PirOperand p2, uint32_t sz2,
                                   uint8_t ptr_bytes);

#endif /* PIR_ANALYSIS_ALIAS_H */

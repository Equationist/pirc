/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_ANALYSIS_LOOPS_H
#define PIR_ANALYSIS_LOOPS_H

#include <stdbool.h>
#include <stdint.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "ir/ir.h"

typedef struct {
    PirBlockId    header;
    PirBlockId    preheader; /* PIR_INVALID_ID until ensured */
    PirBlockIdVec blocks;    /* All blocks belonging to the natural loop */
    bool         *in_loop;   /* Membership bitmap indexed by BlockId */
    uint32_t      num_blocks;
} PirLoop;

typedef struct {
    PIR_VEC(PirLoop) loops;
} PirLoopInfo;

void pir_loops_build(PirLoopInfo *li, const PirCfg *cfg, const PirDom *dom);
void pir_loops_destroy(PirLoopInfo *li);

/* Find existing single preheader or insert a dedicated preheader block before loop->header. */
PirBlockId pir_loop_ensure_preheader(PirModule *mod, PirFunction *fn,
                                     const PirCfg *cfg, PirLoop *loop);

static inline bool pir_loop_is_innermost(const PirLoopInfo *li, uint32_t loop_idx) {
    const PirLoop *lp = &li->loops.data[loop_idx];
    for (uint32_t oi = 0u; oi < li->loops.len; ++oi) {
        if (oi != loop_idx && li->loops.data[oi].header < lp->num_blocks &&
            lp->in_loop[li->loops.data[oi].header]) {
            return false;
        }
    }
    return true;
}

#endif /* PIR_ANALYSIS_LOOPS_H */

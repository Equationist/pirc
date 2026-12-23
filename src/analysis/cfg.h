/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_ANALYSIS_CFG_H
#define PIR_ANALYSIS_CFG_H

#include <stdbool.h>
#include <stdint.h>

#include "ir/ir.h"

typedef struct {
    uint32_t       num_blocks;
    PirBlockIdVec *preds;
    PirBlockIdVec *succs;
    bool          *reachable;
    PirBlockId    *rpo;       /* Reverse post-order of reachable blocks */
    uint32_t       rpo_len;
    uint32_t      *rpo_num;   /* BlockId -> RPO index (PIR_INVALID_ID if unreachable) */
} PirCfg;

void pir_cfg_build(PirCfg *cfg, const PirFunction *fn);
void pir_cfg_destroy(PirCfg *cfg);

static inline bool pir_cfg_has_backedge(const PirCfg *cfg) {
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId u = cfg->rpo[ri];
        uint32_t u_rpo = cfg->rpo_num[u];
        const PirBlockIdVec *sv = &cfg->succs[u];
        for (uint32_t s = 0u; s < sv->len; ++s) {
            PirBlockId v = sv->data[s];
            if (cfg->rpo_num[v] <= u_rpo) {
                return true;
            }
        }
    }
    return false;
}

#endif /* PIR_ANALYSIS_CFG_H */

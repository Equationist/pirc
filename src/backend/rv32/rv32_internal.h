/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_RV32_INTERNAL_H
#define PIR_BACKEND_RV32_INTERNAL_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t rv32_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_CAS:
            return 24u;
        case MI_RV32_ATOMIC_RMW:
            return 20u;
        case MI_RV32_SWITCH_TBL:
            return 14u;
        case MI_RV32_TLS_ADDR:
        case MI_RV32_CALL:
            return 3u;
        case MI_RV32_LI:
        case MI_RV32_SYM_ADDR:
        case MI_RV32_LOAD_IMM_F64:
        case MI_RV32_BCC:
            return 2u;
        default:
            return 1u;
    }
}

static inline bool rv32_branch_needs_relax(bool force_relax, const uint64_t *blk_est_word,
                                           uint32_t cur_blk, uint32_t tgt_blk, uint32_t nblocks) {
    if (force_relax || !blk_est_word || cur_blk >= nblocks || tgt_blk >= nblocks) {
        return true;
    }
    uint64_t dist = (tgt_blk > cur_blk)
        ? (blk_est_word[tgt_blk] - blk_est_word[cur_blk])
        : (blk_est_word[cur_blk + 1u] - blk_est_word[tgt_blk]);
    return dist > 750u;
}

#endif /* PIR_BACKEND_RV32_INTERNAL_H */

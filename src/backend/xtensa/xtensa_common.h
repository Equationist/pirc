/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared Xtensa (32-bit LE, Call0 ABI) inline helpers for ASM and Direct ELF Encoder.
 */

#ifndef PIR_BACKEND_XTENSA_COMMON_H
#define PIR_BACKEND_XTENSA_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

static inline bool xt_is_rel_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: case MCOND_NE:
        case MCOND_LT: case MCOND_GE: case MCOND_GT: case MCOND_LE:
        case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
            return true;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return false;
    }
    return false;
}

static inline uint64_t xt_max_inst_bytes(const MFunc *mf, const MInst *ins, bool inline_jtable) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_SRLI:
            return (ins->aux_id == 1u) ? 9u : 3u;
        case MI_RV32_ADDI:
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI:
        case MI_RV32_SLL:
        case MI_RV32_SRL:
        case MI_RV32_SRA:
            return 6u;
        case MI_RV32_ST:
        case MI_RV32_BCC:
        case MI_T2_SELECT:
            return 9u;
        case MI_RV32_SLT:
        case MI_RV32_SLTU:
        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ:
            return 12u;
        case MI_RV32_LD:
            return 15u;
        case MI_RV32_ATOMIC_RMW:
            return 27u;
        case MI_RV32_ATOMIC_CAS:
            return 21u;
        case MI_RV32_SWITCH_TBL: {
            if (!inline_jtable) return 24u;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint64_t ne = (mf && jtid < mf->jtables.len)
                          ? (uint64_t)mf->jtables.data[jtid].num_entries : 0u;
            return 30u + ne * 4u;
        }
        default:
            return 3u;
    }
}

static inline uint64_t xt_compute_blk_est(const MFunc *mf, const bool *blk_skip,
                                          bool inline_jtable, uint64_t *blk_est) {
    uint32_t nb = mf->blocks.len;
    uint64_t cur = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_est) blk_est[b] = cur;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur += xt_max_inst_bytes(mf, &blk->insts.data[j], inline_jtable);
        }
    }
    if (blk_est) blk_est[nb] = cur;
    return cur;
}

static inline void xt_branch_direct_flags(const uint64_t *blk_est, uint32_t nb,
                                          uint64_t end_off, uint64_t ins_off,
                                          uint32_t target_b,
                                          bool *out_direct_bcc, bool *out_direct_bccz) {
    uint64_t tb_off = (blk_est && target_b < nb) ? blk_est[target_b] : end_off;
    uint64_t dist = (tb_off >= ins_off) ? (tb_off - ins_off) : (ins_off - tb_off);
    *out_direct_bcc  = (dist + 12u <= 120u);
    *out_direct_bccz = (dist + 12u <= 2000u);
}

#endif /* PIR_BACKEND_XTENSA_COMMON_H */

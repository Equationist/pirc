/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for TI MSP430 frame lowering, text assembly,
 * and binary ELF emitters. Strictly header-only (static inline) to keep
 * liveness masks and instruction size estimates in lockstep.
 */

#ifndef PIR_BACKEND_MSP430_COMMON_H
#define PIR_BACKEND_MSP430_COMMON_H

#include "backend/mir.h"

#include <stdint.h>
#include <stdlib.h>

/* Find the last two non-NOP instruction indices in a block. */
static inline void msp_find_tail_insts(const MBlock *blk,
                                       uint32_t *out_last,
                                       uint32_t *out_prev) {
    uint32_t last_idx = UINT32_MAX;
    uint32_t prev_idx = UINT32_MAX;
    for (uint32_t j = blk->insts.len; j-- > 0u; ) {
        if (blk->insts.data[j].op == MI_NOP) continue;
        if (last_idx == UINT32_MAX) last_idx = j;
        else { prev_idx = j; break; }
    }
    *out_last = last_idx;
    *out_prev = prev_idx;
}

/* Physical register read bitmask for an MSP430 MIR instruction. */
static inline uint16_t msp_inst_reads(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R12) | (1u << MSP_R13) | (1u << MSP_R14) |
                               (1u << MSP_R15) | (1u << MSP_SP));
            break;
        case MI_AVR_RET:
            mask |= 0xF7F2u; /* SP, FP, r5..r10, r12..r15 */
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

/* Physical register write bitmask for an MSP430 MIR instruction. */
static inline uint16_t msp_inst_writes(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R11) | (1u << MSP_R12) | (1u << MSP_R13) |
                               (1u << MSP_R14) | (1u << MSP_R15));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        default:
            break;
    }
    return mask;
}

/* Conservative upper-bound byte-size estimate of a single MSP430 MIR instruction. */
static inline uint32_t msp_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_MOV:
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_ICALL:
        case MI_AVR_RET:
        case MI_AVR_ZEXT8:
        case MI_AVR_TRAP:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ADD:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_SEXT8:
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 4u;
        case MI_AVR_LD:
            return (ins->width == 2u && ins->aux_width == 1u) ? 14u : 4u;
        case MI_AVR_ST:
            return (ins->width == 2u && ins->aux_width == 1u) ? 16u : 4u;
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 6u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_BR_CMP:      return 10u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 14u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SELECT:      return 12u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t s = (uint32_t)ins->ops[2].u.imm & 15u;
            uint32_t b = (ins->ops[0].u.preg != ins->ops[1].u.preg) ? 2u : 0u;
            if (s == 15u) return b + 6u;
            if (s >= 8u) {
                b += (ins->op == MI_AVR_SHLI) ? 6u : 4u;
                s -= 8u;
            }
            b += s * ((ins->op == MI_AVR_SHRI) ? 4u : 2u);
            return b;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 20u;
        case MI_AVR_FSHR16I:     return 40u;
        case MI_AVR_ADD_CY:      return 8u;
        case MI_AVR_MUL:         return 24u;
        case MI_AVR_ATOMIC_CAS:  return 28u;
        case MI_AVR_ATOMIC_RMW:  return 36u;
        case MI_AVR_MUL_WIDE:    return 112u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 22u + nent * 2u;
        }
        default:                 return 16u;
    }
}

/* Compute inter-block physical register live-out bitmasks (caller frees result). */
static inline uint16_t *msp_compute_blk_liveness(const MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    uint16_t *blk_use = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_def = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_in  = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_out = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    if (!blk_use || !blk_def || !blk_in || !blk_out) abort();

    const uint16_t non_scratch_mask =
        (uint16_t)(0xFFFFu & ~((1u << MSP_R9) | (1u << MSP_R10) | (1u << MSP_R11)));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            u |= (uint16_t)(msp_inst_reads(ins) & (uint16_t)~d);
            d |= msp_inst_writes(ins);
        }
        blk_use[b] = u;
        blk_def[b] = d;
        blk_in[b]  = u;
    }

    bool live_changed = true;
    while (live_changed) {
        live_changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t out_m = 0u;
            if (blk->succs.len > 0u) {
                for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                    uint32_t sb = blk->succs.data[si];
                    if (sb < nb) out_m |= blk_in[sb];
                }
            } else {
                /* Conservative fallback if a non-terminating block has no recorded succs. */
                bool ends_term = false;
                for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                    MOpcode op = blk->insts.data[j].op;
                    if (op == MI_NOP) continue;
                    ends_term = (op == MI_AVR_RET || op == MI_AVR_TRAP);
                    break;
                }
                if (!ends_term) out_m = non_scratch_mask;
            }
            out_m &= non_scratch_mask;
            uint16_t in_m = (uint16_t)(blk_use[b] | (out_m & (uint16_t)~blk_def[b]));
            if (out_m != blk_out[b] || in_m != blk_in[b]) {
                blk_out[b] = out_m;
                blk_in[b]  = in_m;
                live_changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
    free(blk_in);
    return blk_out;
}

#endif /* PIR_BACKEND_MSP430_COMMON_H */

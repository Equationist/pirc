/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Shared internal helpers for AVR text assembly and binary ELF emitters.
 * Strictly header-only (static inline) to prevent asm/encode drift.
 */

#ifndef PIR_BACKEND_AVR_COMMON_H
#define PIR_BACKEND_AVR_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

/* Find the last two non-NOP instruction indices in a block. */
static inline void avr_find_tail_insts(const MBlock *blk,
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

/* Conservative upper-bound 16-bit word estimate for an AVR MIR instruction. */
static inline uint32_t avr_estimate_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_LI:          return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 4u;
        case MI_AVR_MOV:         return 1u;
        case MI_AVR_SYM_ADDR:    return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 3u;
        case MI_AVR_LD: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            bool pm = (ins->aux_id != 0u);
            if (!pm && disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + ((w == 1u) ? (ins->is_signed ? 4u : 1u) : 3u);
            }
            return 8u;
        }
        case MI_AVR_ST: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            if (disp >= 0 && disp + (int64_t)(w - 1u) <= 63 && ins->ops[0].u.preg != AVR_Z) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + w;
            }
            return 14u;
        }
        case MI_AVR_PUSH:        return 2u;
        case MI_AVR_POP:         return 2u;
        case MI_AVR_IN_SP:       return 2u;
        case MI_AVR_OUT_SP:      return 5u;
        case MI_AVR_ADJ_SP:      return 9u;
        case MI_AVR_ADD:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ADDI:        return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 3u : 4u;
        case MI_AVR_SUB:         return (ins->ops[0].u.preg == ins->ops[2].u.preg && ins->ops[0].u.preg != ins->ops[1].u.preg) ? 6u : (uint32_t)(1u + ins->width);
        case MI_AVR_MUL:         return (ins->width == 1u) ? 3u : 7u;
        case MI_AVR_MUL_WIDE:    return 26u;
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ANDI:
        case MI_AVR_ORI:         return 4u;
        case MI_AVR_XORI:        return 7u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t amt = (uint32_t)ins->ops[2].u.imm;
            if (ins->width == 2u && amt == 15u) return 6u;
            if (ins->width == 1u) return (amt == 7u) ? 4u : (1u + amt);
            if (amt >= 8u) return 5u + (amt - 8u);
            return 1u + 2u * amt;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 9u;
        case MI_AVR_FSHR16I:     return 15u;
        case MI_AVR_ADD_CY:      return 5u;
        case MI_AVR_ZEXT8:       return 2u;
        case MI_AVR_SEXT8:       return 4u;
        case MI_AVR_CMP_SET:     return (ins->ops[2].kind == MOP_PREG) ? 7u : 12u;
        case MI_AVR_SELECT:      return 6u;
        case MI_AVR_ATOMIC_LD:   return 13u;
        case MI_AVR_ATOMIC_ST:   return 13u;
        case MI_AVR_ATOMIC_RMW:  return 18u;
        case MI_AVR_ATOMIC_CAS:  return 19u;
        case MI_AVR_JMP:         return 2u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 5u;
        case MI_AVR_BR_CMP:
            if (ins->ops[1].kind == MOP_PREG) return 5u;
            if ((uint16_t)ins->ops[1].u.imm == 0u) return 5u;
            return 10u;
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_ICALL:       return 2u;
        case MI_AVR_SWITCH_TBL:  return 22u;
        case MI_AVR_RET:         return 1u;
        case MI_AVR_TRAP:        return 2u;
        default:                 return 8u;
    }
}

#endif /* PIR_BACKEND_AVR_COMMON_H */

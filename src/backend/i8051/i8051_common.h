/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Shared internal helpers for Intel 8051 / MCS-51 text assembly and binary
 * ELF emitters. Strictly header-only (static inline) to prevent asm/encode drift.
 */

#ifndef PIR_BACKEND_I8051_COMMON_H
#define PIR_BACKEND_I8051_COMMON_H

#include "backend/mir.h"

#include <stdint.h>

typedef enum {
    I8051_CMP_NORMAL = 0,
    I8051_CMP_ALWAYS_TRUE,
    I8051_CMP_ALWAYS_FALSE
} I8051CmpKind;

/* Find the last two non-NOP instruction indices in a block. */
static inline void i8051_find_tail_insts(const MBlock *blk,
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

/* Normalize immediate comparison lhs <cc> imm into {EQ, NE, LT, GE, CC, CS}. */
static inline I8051CmpKind i8051_norm_cmp_imm(MCond cc, uint8_t w, uint16_t raw_imm,
                                              MCond *out_cc, uint16_t *out_imm) {
    uint16_t imm  = (w == 1u) ? (uint16_t)(raw_imm & 0xFFu) : raw_imm;
    uint16_t smax = (w == 1u) ? 0x007Fu : 0x7FFFu;
    uint16_t smin = (w == 1u) ? 0x0080u : 0x8000u;
    uint16_t umax = (w == 1u) ? 0x00FFu : 0xFFFFu;
    *out_cc  = cc;
    *out_imm = imm;
    switch (cc) {
        case MCOND_EQ:
        case MCOND_NE:
            return I8051_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return I8051_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return I8051_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return I8051_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc  = MCOND_NE;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return I8051_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc  = MCOND_EQ;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return I8051_CMP_NORMAL;
    }
    return I8051_CMP_NORMAL;
}

/* Tight yet strictly safe upper-bound byte estimate per MIR instruction for short-jump safety. */
static inline uint32_t i8051_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_PUSH:
        case MI_AVR_POP:         return 4u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_SYM_ADDR:    return 6u;
        case MI_AVR_ZEXT8:       return 6u;
        case MI_AVR_SEXT8:       return 9u;
        case MI_AVR_ICALL:       return 9u;
        case MI_AVR_ADJ_SP:      return 12u;
        case MI_AVR_LD: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 6u : 7u);
        }
        case MI_AVR_ST: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 3u : 7u);
        }
        case MI_AVR_ADD:         return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_SUB:         return (ins->width == 1u) ? 7u : 13u;
        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t uimm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) return (d == a && (uimm == 1u || (uimm & 0xFFu) == 0xFFu)) ? 2u : 6u;
            if (d == a && (uimm == 1u || uimm == 0xFFFFu)) return 8u;
            return 12u;
        }
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint32_t pb = (d == a || d == b) ? 4u : 6u;
            return (ins->width == 1u) ? pb : (pb * 2u);
        }
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return (ins->width == 1u) ? 7u : 9u;
        case MI_AVR_BR_CMP: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0 &&
                (cc == MCOND_LT || cc == MCOND_GE)) return 8u;
            if (ins->width == 1u) {
                return (cc == MCOND_LT || cc == MCOND_GE || cc == MCOND_GT || cc == MCOND_LE) ? 18u : 11u;
            }
            if (cc == MCOND_CC || cc == MCOND_CS || cc == MCOND_HI || cc == MCOND_LS) return 15u;
            if (cc == MCOND_EQ || cc == MCOND_NE) return 18u;
            return 28u;
        }
        case MI_AVR_CMP_SET:     return 34u;
        case MI_AVR_SELECT:      return (ins->aux_id != 0u) ? 20u : 24u;
        case MI_AVR_MUL:         return (ins->width == 1u) ? 8u : 40u;
        case MI_AVR_MUL_WIDE:    return 140u;
        case MI_AVR_ADD32:       return 32u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint8_t w  = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (w == 1u) return (ins->op == MI_AVR_SARI) ? 24u : 14u;
            if (s == 0u || s == 8u) return 10u;
            if (s == 1u) return 12u;
            if (s == 7u && ins->op != MI_AVR_SARI) return 12u;
            if (s == 6u && ins->op != MI_AVR_SARI) return 24u;
            if (s == 4u && ins->op != MI_AVR_SARI) return 22u;
            if (s == 5u && ins->op != MI_AVR_SARI) return 34u;
            if (s == 15u) return 18u;
            if (s > 8u) return (ins->op == MI_AVR_SARI) ? 28u : 18u;
            return 40u;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 48u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 28u;
        case MI_AVR_ATOMIC_RMW:  return 68u;
        case MI_AVR_ATOMIC_CAS:  return 80u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 32u + nent * 3u;
        }
        default:                 return 32u;
    }
}

#endif /* PIR_BACKEND_I8051_COMMON_H */

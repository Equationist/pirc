/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for MOS 6502, WDC 65C02, and WDC 65816 emitters.
 * Strictly header-only (static inline) so text assembly and ELF32 binary
 * emission share exact ZP layout, comparison normalization, tail branch
 * planning, and conservative instruction-size estimates.
 */

#ifndef PIR_BACKEND_MOS65_COMMON_H
#define PIR_BACKEND_MOS65_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

/* ELF32 SHT_RELA relocation types for EM_MOS (6502) */
#define R_MOS_NONE      0u
#define R_MOS_IMM8      1u
#define R_MOS_ADDR16    2u
#define R_MOS_ADDR16_LO 3u
#define R_MOS_ADDR16_HI 4u
#define R_MOS_ABS32     5u
#define R_MOS_PCREL_8   6u
#define R_MOS_PCREL_16  7u

/* Zero Page byte address for 16-bit virtual register pair r (0..15 -> $00..$1F). */
static inline uint8_t mos65_zp_lo(MPReg r) {
    return (uint8_t)(((uint32_t)r & 15u) * 2u);
}

static inline uint8_t mos65_zp_hi(MPReg r) {
    return (uint8_t)(((uint32_t)r & 15u) * 2u + 1u);
}

static inline MCond mos65_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_LE: return MCOND_GT;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_HI: return MCOND_LS;
        case MCOND_LS: return MCOND_HI;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
}

typedef enum {
    MOS65_CMP_NORMAL = 0,
    MOS65_CMP_ALWAYS_TRUE,
    MOS65_CMP_ALWAYS_FALSE
} Mos65CmpKind;

/* Normalize immediate comparison lhs <cc> imm into {EQ, NE, LT, GE, CC, CS}. */
static inline Mos65CmpKind mos65_norm_cmp_imm(MCond cc, uint8_t w, uint16_t raw_imm,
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
            return MOS65_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return MOS65_CMP_ALWAYS_FALSE;
            return MOS65_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return MOS65_CMP_ALWAYS_TRUE;
            return MOS65_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return MOS65_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return MOS65_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return MOS65_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return MOS65_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return MOS65_CMP_ALWAYS_FALSE;
            return MOS65_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return MOS65_CMP_ALWAYS_TRUE;
            return MOS65_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return MOS65_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc  = MCOND_NE;
                *out_imm = 0u;
                return MOS65_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return MOS65_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return MOS65_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc  = MCOND_EQ;
                *out_imm = 0u;
                return MOS65_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return MOS65_CMP_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return MOS65_CMP_NORMAL;
    }
    return MOS65_CMP_NORMAL;
}

typedef struct {
    uint32_t last_idx;
    uint32_t prev_idx;
    bool     skip_last_jmp;
    bool     invert_br;
    uint32_t inv_tgt_blk;
} Mos65TailPlan;

static inline void mos65_find_tail_insts(const MBlock *blk,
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

static inline Mos65TailPlan mos65_plan_block_tail(const MBlock *blk,
                                                  const uint32_t *blk_redir,
                                                  uint32_t next_b,
                                                  uint32_t nb) {
    Mos65TailPlan p;
    p.last_idx      = UINT32_MAX;
    p.prev_idx      = UINT32_MAX;
    p.skip_last_jmp = false;
    p.invert_br     = false;
    p.inv_tgt_blk   = UINT32_MAX;

    mos65_find_tail_insts(blk, &p.last_idx, &p.prev_idx);
    if (p.last_idx == UINT32_MAX || next_b >= nb) return p;

    const MInst *last = &blk->insts.data[p.last_idx];
    if (last->op != MI_AVR_JMP) return p;

    uint32_t raw_fb = last->ops[0].u.block_id;
    uint32_t f_b    = blk_redir ? blk_redir[raw_fb] : raw_fb;
    if (f_b == next_b) {
        p.skip_last_jmp = true;
        return p;
    }
    if (p.prev_idx != UINT32_MAX) {
        const MInst *prev = &blk->insts.data[p.prev_idx];
        MOpcode pop = prev->op;
        if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
            uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
            uint32_t raw_tb   = prev->ops[t_op_idx].u.block_id;
            uint32_t t_b      = blk_redir ? blk_redir[raw_tb] : raw_tb;
            if (t_b == next_b) {
                p.invert_br     = true;
                p.inv_tgt_blk   = f_b;
                p.skip_last_jmp = true;
            }
        }
    }
    return p;
}

/* Strictly safe upper-bound byte estimate per MIR instruction for 6502 / 65C02. */
static inline uint32_t mos6502_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_ZEXT8:       return 8u;
        case MI_AVR_ICALL:       return 11u;
        case MI_AVR_SEXT8:       return 12u;
        case MI_AVR_ADJ_SP:      return 14u;
        case MI_AVR_PUSH:
        case MI_AVR_POP:         return 26u;
        case MI_AVR_LD:
        case MI_AVR_ST:          return 28u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:        return 16u;
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 14u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 10u;
        case MI_AVR_BR_CMP:      return 28u;
        case MI_AVR_CMP_SET:     return 36u;
        case MI_AVR_SELECT:      return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 36u;
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 44u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 18u;
        case MI_AVR_ATOMIC_RMW:  return 80u;
        case MI_AVR_ATOMIC_CAS:  return 76u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 36u + nent * 2u;
        }
        default:                 return 32u;
    }
}

/* Strictly safe upper-bound byte estimate per MIR instruction for 65816 native 16-bit mode. */
static inline uint32_t mos65816_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:      return 4u;
        case MI_AVR_LI:
        case MI_AVR_SYM_ADDR:    return 5u;
        case MI_AVR_ZEXT8:       return 7u;
        case MI_AVR_ICALL:       return 10u;
        case MI_AVR_ADJ_SP:      return 8u;
        case MI_AVR_PUSH:
        case MI_AVR_POP:         return 14u;
        case MI_AVR_SEXT8:       return 16u;
        case MI_AVR_LD:
        case MI_AVR_ST:          return 18u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 10u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 14u;
        case MI_AVR_BR_CMP:      return 24u;
        case MI_AVR_CMP_SET:     return 32u;
        case MI_AVR_SELECT:      return 20u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 28u;
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 34u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 16u;
        case MI_AVR_ATOMIC_RMW:  return 64u;
        case MI_AVR_ATOMIC_CAS:  return 60u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 28u + nent * 2u;
        }
        default:                 return 28u;
    }
}

#endif /* PIR_BACKEND_MOS65_COMMON_H */

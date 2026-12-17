/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for STMicroelectronics STM8 text assembly and binary
 * ELF32 emitters. Strictly header-only (static inline) to prevent asm/encode drift.
 */

#ifndef PIR_BACKEND_STM8_COMMON_H
#define PIR_BACKEND_STM8_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

/* Internal emitter byte temporaries in STM8 zero-page (0x1E..0x25). */
#define STM8_T0 0x1Eu
#define STM8_T1 0x1Fu
#define STM8_T2 0x20u
#define STM8_T3 0x21u
#define STM8_T4 0x22u
#define STM8_T5 0x23u
#define STM8_T6 0x24u
#define STM8_T7 0x25u

/* Big-endian zero-page address for 16-bit virtual register r (0..13, 15=FP).
 * High byte (MSB) at 2*idx, low byte (LSB) at 2*idx + 1.
 * Note: STM8_SP (14) is the hardware 16-bit SP register (never a ZP slot). */
static inline uint8_t stm8_zp_hi(MPReg r) {
    static const uint8_t HI_ADDR[16] = {
        0x00u, 0x02u, 0x04u, 0x06u, /* r0..r3  */
        0x08u, 0x0Au, 0x0Cu, 0x0Eu, /* r4..r7  */
        0x10u, 0x12u, 0x14u, 0x16u, /* r8..r11 */
        0x18u, 0x1Au, 0x00u, 0x1Cu  /* r12, r13, (sp), fp */
    };
    return HI_ADDR[(uint32_t)r & 15u];
}

static inline uint8_t stm8_zp_lo(MPReg r) {
    return (uint8_t)(stm8_zp_hi(r) + 1u);
}

/* STM8 short conditional branch opcode for MCond (verified against sdasstm8). */
static inline uint8_t stm8_jr_opcode(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return 0x27u; /* jreq  */
        case MCOND_NE: return 0x26u; /* jrne  */
        case MCOND_LT: return 0x2Fu; /* jrslt */
        case MCOND_GE: return 0x2Eu; /* jrsge */
        case MCOND_GT: return 0x2Cu; /* jrsgt */
        case MCOND_LE: return 0x2Du; /* jrsle */
        case MCOND_CC: return 0x25u; /* jrult / jrc  */
        case MCOND_CS: return 0x24u; /* jruge / jrnc */
        case MCOND_HI: return 0x22u; /* jrugt */
        case MCOND_LS: return 0x23u; /* jrule */
        case MCOND_MI: return 0x2Bu; /* jrmi  */
        case MCOND_PL: return 0x2Au; /* jrpl  */
        case MCOND_VS: return 0x29u; /* jrv   */
        case MCOND_VC: return 0x28u; /* jrnv  */
        case MCOND_P:  return 0x27u;
        case MCOND_NP: return 0x26u;
    }
    return 0x27u;
}

static inline const char *stm8_jr_mnem(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return "jreq";
        case MCOND_NE: return "jrne";
        case MCOND_LT: return "jrslt";
        case MCOND_GE: return "jrsge";
        case MCOND_GT: return "jrsgt";
        case MCOND_LE: return "jrsle";
        case MCOND_CC: return "jrult";
        case MCOND_CS: return "jruge";
        case MCOND_HI: return "jrugt";
        case MCOND_LS: return "jrule";
        case MCOND_MI: return "jrmi";
        case MCOND_PL: return "jrpl";
        case MCOND_VS: return "jrv";
        case MCOND_VC: return "jrnv";
        case MCOND_P:  return "jreq";
        case MCOND_NP: return "jrne";
    }
    return "jreq";
}

typedef struct {
    uint32_t last_idx;
    uint32_t prev_idx;
    bool     skip_last_jmp;
    bool     invert_br;
    uint32_t inv_tgt_blk;
} Stm8TailPlan;

/* Find the last two non-NOP instruction indices in a block. */
static inline void stm8_find_tail_insts(const MBlock *blk,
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

/* Plan fallthrough JMP elision and conditional branch inversion skipping MI_NOPs. */
static inline Stm8TailPlan stm8_plan_block_tail(const MBlock *blk,
                                                const uint32_t *blk_redir,
                                                uint32_t next_b,
                                                uint32_t nb) {
    Stm8TailPlan p;
    p.last_idx      = UINT32_MAX;
    p.prev_idx      = UINT32_MAX;
    p.skip_last_jmp = false;
    p.invert_br     = false;
    p.inv_tgt_blk   = UINT32_MAX;

    stm8_find_tail_insts(blk, &p.last_idx, &p.prev_idx);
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

/* Intra-block X-register, constant & symbol-address cache shared by asm & encode emitters. */
typedef struct {
    bool        x_has_reg;
    MPReg       x_reg;
    bool        x_has_imm;
    uint16_t    x_imm;
    bool        reg_imm_ok[16];
    uint16_t    reg_imm[16];
    bool        reg_sym_ok[16];
    const char *reg_sym[16];
    int64_t     reg_sym_off[16];
} Stm8Cache;

static inline void stm8_cache_reset(Stm8Cache *st) {
    st->x_has_reg = false;
    st->x_reg     = MREG_NONE;
    st->x_has_imm = false;
    st->x_imm     = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        st->reg_imm_ok[i] = false;
        st->reg_sym_ok[i] = false;
    }
}

static inline void stm8_cache_kill_x(Stm8Cache *st) {
    st->x_has_reg = false;
    st->x_reg     = MREG_NONE;
    st->x_has_imm = false;
}

static inline void stm8_cache_set_x(Stm8Cache *st, MPReg r) {
    uint32_t idx = (uint32_t)r & 15u;
    st->x_has_reg = true;
    st->x_reg     = r;
    st->x_has_imm = (r != STM8_SP) && st->reg_imm_ok[idx];
    st->x_imm     = st->reg_imm[idx];
}

static inline void stm8_cache_kill_reg(Stm8Cache *st, MPReg r) {
    uint32_t idx = (uint32_t)r & 15u;
    st->reg_imm_ok[idx] = false;
    st->reg_sym_ok[idx] = false;
    if (st->x_has_reg && st->x_reg == r) {
        st->x_has_reg = false;
        st->x_reg     = MREG_NONE;
    }
}

static inline void stm8_cache_set_imm(Stm8Cache *st, MPReg r, uint16_t imm) {
    if (r != STM8_SP) {
        uint32_t idx = (uint32_t)r & 15u;
        st->reg_imm_ok[idx] = true;
        st->reg_imm[idx]    = imm;
    }
    st->x_has_imm = true;
    st->x_imm     = imm;
}

static inline void stm8_cache_set_sym(Stm8Cache *st, MPReg r, const char *sym, int64_t off) {
    uint32_t idx = (uint32_t)r & 15u;
    st->reg_sym_ok[idx]  = true;
    st->reg_sym[idx]     = sym;
    st->reg_sym_off[idx] = off;
}

/* Conservative upper-bound byte estimate per MIR instruction for short-branch safety. */
static inline uint32_t stm8_est_inst_bytes(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:         return 1u;
        case MI_AVR_TRAP:
        case MI_AVR_JMP:
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:      return 4u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ZEXT8:       return 6u;
        case MI_AVR_SEXT8:       return 12u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:        return 8u;
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 12u;
        case MI_AVR_LD:          return (ins->width == 1u && ins->is_signed) ? 16u : 10u;
        case MI_AVR_ST:          return 12u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_BR_CMP:      return 12u;
        case MI_AVR_CMP_SET:     return 16u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_UDIV:        return 12u;
        case MI_AVR_MUL:         return (ins->width == 1u) ? 10u : 34u;
        case MI_AVR_MUL_WIDE:    return 104u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 20u;
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 20u;
        case MI_AVR_SWITCH_TBL:  return 16u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 16u;
        case MI_AVR_ATOMIC_RMW:  return 44u;
        case MI_AVR_ATOMIC_CAS:  return 48u;
        default:                 return 24u;
    }
}

#endif /* PIR_BACKEND_STM8_COMMON_H */

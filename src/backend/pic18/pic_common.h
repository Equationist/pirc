/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for PIC18 and PIC16 Enhanced Mid-Range emitters.
 * Strictly header-only (static inline) so both text asm and binary encoders
 * share exact instruction size estimates and non-NOP tail branch analysis.
 */

#ifndef PIR_BACKEND_PIC_COMMON_H
#define PIR_BACKEND_PIC_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool    valid;
    bool    was_volatile;
    MPReg   base;
    int16_t disp;
} PicFsr0State;

static inline void pic_fsr0_invalidate_all(PicFsr0State *st) {
    st->valid        = false;
    st->was_volatile = false;
}

static inline void pic_fsr0_invalidate_reg(PicFsr0State *st, MPReg r) {
    if (st->valid && st->base == r) {
        st->valid        = false;
        st->was_volatile = false;
    }
}

/* Maintain airtight FSR0 tracking: invalidate if ins modifies fsr0_base or FSR0. */
static inline void pic_fsr0_post_inst(PicFsr0State *st, const MInst *ins) {
    if (ins->op == MI_AVR_CALL || ins->op == MI_AVR_ICALL || ins->op == MI_AVR_SWITCH_TBL ||
        ins->op == MI_AVR_JMP || ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z ||
        ins->op == MI_AVR_BR_CMP || ins->op == MI_AVR_RET || ins->op == MI_AVR_TRAP) {
        pic_fsr0_invalidate_all(st);
    } else if (ins->op == MI_AVR_PUSH || ins->op == MI_AVR_POP ||
               ins->op == MI_AVR_OUT_SP || ins->op == MI_AVR_ADJ_SP) {
        pic_fsr0_invalidate_reg(st, PIC_SP);
        if (ins->op == MI_AVR_POP && ins->op_count >= 1u) {
            pic_fsr0_invalidate_reg(st, ins->ops[0].u.preg);
        }
    } else if (ins->op != MI_AVR_LD && ins->op != MI_AVR_ST &&
               ins->op != MI_AVR_ATOMIC_LD && ins->op != MI_AVR_ATOMIC_ST) {
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                pic_fsr0_invalidate_reg(st, ins->ops[k].u.preg);
            }
        }
    }
}

typedef struct {
    uint32_t last_idx;
    uint32_t prev_idx;
    bool     skip_last_jmp;
    bool     invert_br;
    uint32_t inv_tgt_blk;
} PicTailPlan;

/* Find the last two non-NOP instruction indices in a block. */
static inline void pic_find_tail_insts(const MBlock *blk,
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
static inline PicTailPlan pic_plan_block_tail(const MBlock *blk,
                                              const uint32_t *blk_redir,
                                              uint32_t next_b,
                                              uint32_t nb) {
    PicTailPlan p;
    p.last_idx      = UINT32_MAX;
    p.prev_idx      = UINT32_MAX;
    p.skip_last_jmp = false;
    p.invert_br     = false;
    p.inv_tgt_blk   = UINT32_MAX;

    pic_find_tail_insts(blk, &p.last_idx, &p.prev_idx);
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

/* Conservative upper-bound 16-bit word estimate for a PIC18 MIR instruction. */
static inline uint32_t pic18_est_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_POP:
        case MI_AVR_ZEXT8:       return 4u;
        case MI_AVR_SEXT8:
        case MI_AVR_PUSH:        return 5u;
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:      return 6u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_LD:
        case MI_AVR_ST:          return 12u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 18u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 16u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
        case MI_AVR_SWITCH_TBL:  return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 26u;
        case MI_AVR_MUL:         return 32u;
        case MI_AVR_MUL_WIDE:    return 48u;
        case MI_AVR_ATOMIC_RMW:  return 54u;
        case MI_AVR_ATOMIC_CAS:  return 62u;
        default:                 return 16u;
    }
}

/* Conservative upper-bound 14-bit word estimate for a PIC16 MIR instruction. */
static inline uint32_t pic16_est_inst_words(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ZEXT8:       return 4u;
        case MI_AVR_SEXT8:       return 6u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_LD:
        case MI_AVR_ST:          return 10u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 16u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 18u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 20u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 16u;
            return 10u + nent * 2u;
        }
        case MI_AVR_ATOMIC_RMW:  return 54u;
        case MI_AVR_ATOMIC_CAS:  return 46u;
        default:                 return 16u;
    }
}

#endif /* PIR_BACKEND_PIC_COMMON_H */

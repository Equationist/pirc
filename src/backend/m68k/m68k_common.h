/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PIR_BACKEND_M68K_COMMON_H
#define PIR_BACKEND_M68K_COMMON_H

/*
 * Shared Motorola 68000 / 68040 helpers used by both m68k_asm.c and m68k_encode.c:
 *   - Register class predicates
 *   - Condition-code (CCR) tracking after MIR instructions
 *   - Block-local scratch register liveness (excluding %d5 when saved/promoted)
 */

#include "backend/mir.h"

static inline bool m68k_is_a_reg(MPReg r) {
    return r >= 8u && r < 16u;
}

static inline bool m68k_is_fp_preg(MPReg r) {
    return r >= 32u && r < 40u;
}

static inline void m68k_update_cc(MPReg *cc_reg, bool *cc_v_zero, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;
        case MI_T2_LI:
        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d) && !m68k_is_fp_preg(d)) {
                if (ins->op == MI_T2_MOV && ins->ops[1].u.preg == d) return; /* emitted nothing */
                *cc_reg    = d;
                *cc_v_zero = true;
            }
            /* Note: movea.l does NOT alter condition codes on M68k! */
            return;
        }
        case MI_T2_LD: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return; /* movea.l doesn't modify CCR */
            if (ins->width == 4u || (ins->is_signed && (ins->aux_id & 2u) == 0u)) {
                *cc_reg    = d;
                *cc_v_zero = true;
            } else {
                /* Subword unsigned move.b/move.w sets CCR from byte/word, not full 32-bit! */
                *cc_reg    = MREG_NONE;
                *cc_v_zero = false;
            }
            return;
        }
        case MI_T2_AND: case MI_T2_ANDI:
        case MI_T2_OR:  case MI_T2_ORI:
        case MI_T2_XOR: case MI_T2_XORI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d)) {
                *cc_reg    = d;
                *cc_v_zero = true;
            } else {
                *cc_reg    = MREG_NONE;
                *cc_v_zero = false;
            }
            return;
        }
        case MI_T2_ADD: case MI_T2_SUB: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return; /* adda.l does not modify CCR */
            *cc_reg    = d;
            *cc_v_zero = false;
            return;
        }
        case MI_T2_ADDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (m68k_is_a_reg(d)) return; /* lea/adda.l/movea.l do not modify CCR */
            if (m68k_is_a_reg(s) && imm != 0 && imm >= -32768 && imm <= 32767) {
                *cc_reg    = d;
                *cc_v_zero = true; /* ends with move.l %a0, d */
                return;
            }
            if (imm == 0 && d == s) return; /* emitted nothing */
            *cc_reg    = d;
            *cc_v_zero = (imm == 0) || (ins->aux_id == 1u);
            return;
        }
        case MI_T2_ST:
        case MI_T2_ST_IDX:
            /* move.{b,w,l} to memory modifies CCR (from stored width, not necessarily 32-bit)! */
            *cc_reg    = MREG_NONE;
            *cc_v_zero = false;
            return;
        case MI_T2_ADJ_SP:
            /* lea/adda.l to %sp does not modify CCR */
            return;
        default:
            *cc_reg    = MREG_NONE;
            *cc_v_zero = false;
            return;
    }
}

/* Exclude %d5 whenever saved/used (bit 5 in used_callee_gp_mask), since frame
 * lowering may promote a cross-block spill slot into %d5. */
static inline bool m68k_is_scratch_d(const MFunc *mf, MPReg r) {
    bool d5_used = (mf != NULL && (mf->used_callee_gp_mask & (1u << 5u)) != 0u);
    return (!d5_used && r == M68K_D5) || r == M68K_D6 || r == M68K_D7;
}

static inline bool m68k_scratch_dead_after(const MFunc *mf, const MBlock *blk,
                                           uint32_t pos, MPReg r) {
    if (!m68k_is_scratch_d(mf, r)) return false;
    for (uint32_t k = pos + 1u; k < blk->insts.len; ++k) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_use && ins->ops[o].u.preg == r) {
                return false;
            }
        }
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_def && ins->ops[o].u.preg == r) {
                return true;
            }
        }
    }
    return true;
}

#endif /* PIR_BACKEND_M68K_COMMON_H */

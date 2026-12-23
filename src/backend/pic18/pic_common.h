/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for PIC18 and PIC16 Enhanced Mid-Range emitters.
 * Strictly header-only (static inline) for FSR0 value tracking and
 * declarative instruction-size estimates.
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

/* Declarative upper-bound 16-bit word estimate for a PIC18 MIR instruction. */
static inline uint32_t pic18_est_inst_words(const MInst *ins) {
    static const uint8_t SZ[MI_AVR_TRAP - MI_AVR_LI + 1u] = {
        [MI_AVR_LI         - MI_AVR_LI] =  4u, [MI_AVR_MOV        - MI_AVR_LI] =  4u,
        [MI_AVR_SYM_ADDR   - MI_AVR_LI] =  4u, [MI_AVR_LD         - MI_AVR_LI] = 12u,
        [MI_AVR_ST         - MI_AVR_LI] = 12u, [MI_AVR_PUSH       - MI_AVR_LI] =  5u,
        [MI_AVR_POP        - MI_AVR_LI] =  4u, [MI_AVR_IN_SP      - MI_AVR_LI] =  4u,
        [MI_AVR_OUT_SP     - MI_AVR_LI] =  4u, [MI_AVR_ADJ_SP     - MI_AVR_LI] =  6u,
        [MI_AVR_ADD        - MI_AVR_LI] =  8u, [MI_AVR_ADDI       - MI_AVR_LI] =  8u,
        [MI_AVR_SUB        - MI_AVR_LI] =  8u, [MI_AVR_MUL        - MI_AVR_LI] = 32u,
        [MI_AVR_MUL_WIDE   - MI_AVR_LI] = 48u, [MI_AVR_AND        - MI_AVR_LI] =  8u,
        [MI_AVR_ANDI       - MI_AVR_LI] =  8u, [MI_AVR_OR         - MI_AVR_LI] =  8u,
        [MI_AVR_ORI        - MI_AVR_LI] =  8u, [MI_AVR_XOR        - MI_AVR_LI] =  8u,
        [MI_AVR_XORI       - MI_AVR_LI] =  8u, [MI_AVR_SHL        - MI_AVR_LI] = 24u,
        [MI_AVR_SHLI       - MI_AVR_LI] = 26u, [MI_AVR_SHR        - MI_AVR_LI] = 24u,
        [MI_AVR_SHRI       - MI_AVR_LI] = 26u, [MI_AVR_SAR        - MI_AVR_LI] = 24u,
        [MI_AVR_SARI       - MI_AVR_LI] = 26u, [MI_AVR_SEXT8      - MI_AVR_LI] =  5u,
        [MI_AVR_ZEXT8      - MI_AVR_LI] =  4u, [MI_AVR_CMP_SET    - MI_AVR_LI] = 24u,
        [MI_AVR_SELECT     - MI_AVR_LI] = 14u, [MI_AVR_ATOMIC_LD  - MI_AVR_LI] = 18u,
        [MI_AVR_ATOMIC_ST  - MI_AVR_LI] = 18u, [MI_AVR_ATOMIC_RMW - MI_AVR_LI] = 54u,
        [MI_AVR_ATOMIC_CAS - MI_AVR_LI] = 62u, [MI_AVR_JMP        - MI_AVR_LI] =  2u,
        [MI_AVR_BR_NZ      - MI_AVR_LI] =  8u, [MI_AVR_BR_Z       - MI_AVR_LI] =  8u,
        [MI_AVR_BR_CMP     - MI_AVR_LI] = 16u, [MI_AVR_CALL       - MI_AVR_LI] =  2u,
        [MI_AVR_ICALL      - MI_AVR_LI] =  6u, [MI_AVR_SWITCH_TBL - MI_AVR_LI] = 24u,
        [MI_AVR_RET        - MI_AVR_LI] =  1u, [MI_AVR_TRAP       - MI_AVR_LI] =  1u,
    };
    if (ins->op == MI_NOP)  return 0u;
    if (ins->op == MI_COPY) return 4u;
    if (ins->op >= MI_AVR_LI && ins->op <= MI_AVR_TRAP) {
        uint8_t s = SZ[ins->op - MI_AVR_LI];
        if (s != 0u) return s;
    }
    return 16u;
}

/* Declarative upper-bound 14-bit word estimate for a PIC16 MIR instruction. */
static inline uint32_t pic16_est_inst_words(const MFunc *mf, const MInst *ins) {
    static const uint8_t SZ[MI_AVR_TRAP - MI_AVR_LI + 1u] = {
        [MI_AVR_LI         - MI_AVR_LI] =  4u, [MI_AVR_MOV        - MI_AVR_LI] =  4u,
        [MI_AVR_SYM_ADDR   - MI_AVR_LI] =  4u, [MI_AVR_LD         - MI_AVR_LI] = 10u,
        [MI_AVR_ST         - MI_AVR_LI] = 10u, [MI_AVR_PUSH       - MI_AVR_LI] =  4u,
        [MI_AVR_POP        - MI_AVR_LI] =  4u, [MI_AVR_IN_SP      - MI_AVR_LI] =  4u,
        [MI_AVR_OUT_SP     - MI_AVR_LI] =  4u, [MI_AVR_ADJ_SP     - MI_AVR_LI] =  4u,
        [MI_AVR_ADD        - MI_AVR_LI] =  8u, [MI_AVR_ADDI       - MI_AVR_LI] =  8u,
        [MI_AVR_SUB        - MI_AVR_LI] =  8u, [MI_AVR_AND        - MI_AVR_LI] =  8u,
        [MI_AVR_ANDI       - MI_AVR_LI] =  8u, [MI_AVR_OR         - MI_AVR_LI] =  8u,
        [MI_AVR_ORI        - MI_AVR_LI] =  8u, [MI_AVR_XOR        - MI_AVR_LI] =  8u,
        [MI_AVR_XORI       - MI_AVR_LI] =  8u, [MI_AVR_SHL        - MI_AVR_LI] = 24u,
        [MI_AVR_SHLI       - MI_AVR_LI] = 20u, [MI_AVR_SHR        - MI_AVR_LI] = 24u,
        [MI_AVR_SHRI       - MI_AVR_LI] = 20u, [MI_AVR_SAR        - MI_AVR_LI] = 24u,
        [MI_AVR_SARI       - MI_AVR_LI] = 20u, [MI_AVR_SEXT8      - MI_AVR_LI] =  6u,
        [MI_AVR_ZEXT8      - MI_AVR_LI] =  4u, [MI_AVR_CMP_SET    - MI_AVR_LI] = 24u,
        [MI_AVR_SELECT     - MI_AVR_LI] = 14u, [MI_AVR_ATOMIC_LD  - MI_AVR_LI] = 16u,
        [MI_AVR_ATOMIC_ST  - MI_AVR_LI] = 16u, [MI_AVR_ATOMIC_RMW - MI_AVR_LI] = 54u,
        [MI_AVR_ATOMIC_CAS - MI_AVR_LI] = 46u, [MI_AVR_JMP        - MI_AVR_LI] =  2u,
        [MI_AVR_BR_NZ      - MI_AVR_LI] =  8u, [MI_AVR_BR_Z       - MI_AVR_LI] =  8u,
        [MI_AVR_BR_CMP     - MI_AVR_LI] = 18u, [MI_AVR_CALL       - MI_AVR_LI] =  2u,
        [MI_AVR_ICALL      - MI_AVR_LI] =  4u, [MI_AVR_RET        - MI_AVR_LI] =  1u,
        [MI_AVR_TRAP       - MI_AVR_LI] =  1u,
    };
    if (ins->op == MI_NOP)  return 0u;
    if (ins->op == MI_COPY) return 4u;
    if (ins->op == MI_AVR_SWITCH_TBL) {
        uint32_t jtid = ins->ops[1].u.jtable_id;
        uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 16u;
        return 10u + nent * 2u;
    }
    if (ins->op >= MI_AVR_LI && ins->op <= MI_AVR_TRAP) {
        uint8_t s = SZ[ins->op - MI_AVR_LI];
        if (s != 0u) return s;
    }
    return 16u;
}

#endif /* PIR_BACKEND_PIC_COMMON_H */

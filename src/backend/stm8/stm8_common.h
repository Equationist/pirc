/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for STMicroelectronics STM8 unified ASM / ELF32 emitter.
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

/* Paired STM8 short conditional branch opcode & mnemonic table indexed by MCond. */
typedef struct {
    uint8_t     opc;
    const char *mnem;
} Stm8JrCc;

static inline Stm8JrCc stm8_jr_cc(MCond cc) {
    static const Stm8JrCc T[16] = {
        [MCOND_EQ] = { 0x27u, "jreq"  }, [MCOND_NE] = { 0x26u, "jrne"  },
        [MCOND_CS] = { 0x24u, "jruge" }, [MCOND_CC] = { 0x25u, "jrult" },
        [MCOND_MI] = { 0x2Bu, "jrmi"  }, [MCOND_PL] = { 0x2Au, "jrpl"  },
        [MCOND_VS] = { 0x29u, "jrv"   }, [MCOND_VC] = { 0x28u, "jrnv"  },
        [MCOND_HI] = { 0x22u, "jrugt" }, [MCOND_LS] = { 0x23u, "jrule" },
        [MCOND_GE] = { 0x2Eu, "jrsge" }, [MCOND_LT] = { 0x2Fu, "jrslt" },
        [MCOND_GT] = { 0x2Cu, "jrsgt" }, [MCOND_LE] = { 0x2Du, "jrsle" },
        [MCOND_P]  = { 0x27u, "jreq"  }, [MCOND_NP] = { 0x26u, "jrne"  },
    };
    return T[(uint32_t)cc & 15u];
}

static inline uint8_t stm8_jr_opcode(MCond cc)    { return stm8_jr_cc(cc).opc; }
static inline const char *stm8_jr_mnem(MCond cc)  { return stm8_jr_cc(cc).mnem; }

/* Intra-block X-register, constant & symbol-address cache. */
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

/* Declarative upper-bound byte estimate per MIR instruction for short-branch safety. */
static inline uint32_t stm8_est_inst_bytes(const MInst *ins) {
    static const uint8_t SZ[MI_AVR_TRAP - MI_AVR_LI + 1u] = {
        [MI_AVR_LI         - MI_AVR_LI] =   6u, [MI_AVR_MOV        - MI_AVR_LI] =   6u,
        [MI_AVR_SYM_ADDR   - MI_AVR_LI] =   6u, [MI_AVR_LD         - MI_AVR_LI] =  10u,
        [MI_AVR_ST         - MI_AVR_LI] =  12u, [MI_AVR_PUSH       - MI_AVR_LI] =   4u,
        [MI_AVR_POP        - MI_AVR_LI] =   4u, [MI_AVR_IN_SP      - MI_AVR_LI] =   4u,
        [MI_AVR_OUT_SP     - MI_AVR_LI] =   4u, [MI_AVR_ADJ_SP     - MI_AVR_LI] =   6u,
        [MI_AVR_ADD        - MI_AVR_LI] =   8u, [MI_AVR_ADDI       - MI_AVR_LI] =   8u,
        [MI_AVR_SUB        - MI_AVR_LI] =   8u, [MI_AVR_MUL        - MI_AVR_LI] =  34u,
        [MI_AVR_MUL_WIDE   - MI_AVR_LI] = 104u, [MI_AVR_UDIV       - MI_AVR_LI] =  12u,
        [MI_AVR_AND        - MI_AVR_LI] =  12u, [MI_AVR_ANDI       - MI_AVR_LI] =  12u,
        [MI_AVR_OR         - MI_AVR_LI] =  12u, [MI_AVR_ORI        - MI_AVR_LI] =  12u,
        [MI_AVR_XOR        - MI_AVR_LI] =  12u, [MI_AVR_XORI       - MI_AVR_LI] =  12u,
        [MI_AVR_SHL        - MI_AVR_LI] =  20u, [MI_AVR_SHLI       - MI_AVR_LI] =  20u,
        [MI_AVR_SHR        - MI_AVR_LI] =  20u, [MI_AVR_SHRI       - MI_AVR_LI] =  20u,
        [MI_AVR_SAR        - MI_AVR_LI] =  20u, [MI_AVR_SARI       - MI_AVR_LI] =  20u,
        [MI_AVR_SEXT8      - MI_AVR_LI] =  12u, [MI_AVR_ZEXT8      - MI_AVR_LI] =   6u,
        [MI_AVR_CMP_SET    - MI_AVR_LI] =  16u, [MI_AVR_SELECT     - MI_AVR_LI] =  14u,
        [MI_AVR_ATOMIC_LD  - MI_AVR_LI] =  16u, [MI_AVR_ATOMIC_ST  - MI_AVR_LI] =  16u,
        [MI_AVR_ATOMIC_RMW - MI_AVR_LI] =  44u, [MI_AVR_ATOMIC_CAS - MI_AVR_LI] =  48u,
        [MI_AVR_JMP        - MI_AVR_LI] =   4u, [MI_AVR_BR_NZ      - MI_AVR_LI] =   8u,
        [MI_AVR_BR_Z       - MI_AVR_LI] =   8u, [MI_AVR_BR_CMP     - MI_AVR_LI] =  12u,
        [MI_AVR_CALL       - MI_AVR_LI] =   4u, [MI_AVR_ICALL      - MI_AVR_LI] =   4u,
        [MI_AVR_SWITCH_TBL - MI_AVR_LI] =  16u, [MI_AVR_RET        - MI_AVR_LI] =   1u,
        [MI_AVR_TRAP       - MI_AVR_LI] =   4u,
    };
    if (ins->op == MI_NOP)  return 0u;
    if (ins->op == MI_COPY) return 6u;
    if (ins->op == MI_AVR_LD && ins->width == 1u && ins->is_signed) return 16u;
    if (ins->op == MI_AVR_MUL && ins->width == 1u) return 10u;
    if (ins->op >= MI_AVR_LI && ins->op <= MI_AVR_TRAP) {
        uint8_t s = SZ[ins->op - MI_AVR_LI];
        if (s != 0u) return s;
    }
    return 24u;
}

#endif /* PIR_BACKEND_STM8_COMMON_H */

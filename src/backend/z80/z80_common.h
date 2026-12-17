/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers and low-level Z80 instruction sink interface shared by
 * z80_asm.c (text assembly) and z80_encode.c (direct ELF32 binary encoder).
 * Single-source MIR -> Z80 lowering guarantees 100% asm/encode parity.
 */

#ifndef PIR_BACKEND_Z80_COMMON_H
#define PIR_BACKEND_Z80_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    Z80_CMP_NORMAL = 0,
    Z80_CMP_ALWAYS_TRUE,
    Z80_CMP_ALWAYS_FALSE
} Z80CmpKind;

/* Z80 8-bit register encoding (matches hardware bit fields 0..7) */
typedef enum {
    Z80_R8_B   = 0u,
    Z80_R8_C   = 1u,
    Z80_R8_D   = 2u,
    Z80_R8_E   = 3u,
    Z80_R8_H   = 4u,
    Z80_R8_L   = 5u,
    Z80_R8_MHL = 6u, /* (HL) */
    Z80_R8_A   = 7u
} Z80Reg8;

/* Z80 16-bit pair encoding */
typedef enum {
    Z80_RR_BC = 0u,
    Z80_RR_DE = 1u,
    Z80_RR_HL = 2u,
    Z80_RR_SP = 3u,
    Z80_RR_AF = 4u,
    Z80_RR_IX = 5u,
    Z80_RR_IY = 6u
} Z80Reg16;

/* Z80 8-bit ALU op encoding (matches hardware bit fields 0..7) */
typedef enum {
    Z80_ALU_ADD = 0u,
    Z80_ALU_ADC = 1u,
    Z80_ALU_SUB = 2u,
    Z80_ALU_SBC = 3u,
    Z80_ALU_AND = 4u,
    Z80_ALU_XOR = 5u,
    Z80_ALU_OR  = 6u,
    Z80_ALU_CP  = 7u
} Z80AluOp;

/* Z80 CB shift/rotate op encoding */
typedef enum {
    Z80_CB_RLC = 0u,
    Z80_CB_RRC = 1u,
    Z80_CB_RL  = 2u,
    Z80_CB_RR  = 3u,
    Z80_CB_SLA = 4u,
    Z80_CB_SRA = 5u,
    Z80_CB_SRL = 7u
} Z80CbOp;

/* Single-byte accumulator/flag ops */
typedef enum {
    Z80_MISC_RLCA = 0x07u,
    Z80_MISC_RRCA = 0x0Fu,
    Z80_MISC_RLA  = 0x17u,
    Z80_MISC_RRA  = 0x1Fu,
    Z80_MISC_CPL  = 0x2Fu,
    Z80_MISC_SCF  = 0x37u,
    Z80_MISC_CCF  = 0x3Fu
} Z80MiscOp;

/* Z80 condition code encoding (matches JP cc hardware bit fields 0..7; AL=8 unconditional) */
typedef enum {
    Z80_CC_NZ = 0u,
    Z80_CC_Z  = 1u,
    Z80_CC_NC = 2u,
    Z80_CC_C  = 3u,
    Z80_CC_PO = 4u,
    Z80_CC_PE = 5u,
    Z80_CC_P  = 6u,
    Z80_CC_M  = 7u,
    Z80_CC_AL = 8u
} Z80Cond;

typedef struct Z80LowSink {
    void *ctx;
    void (*ld_r_r)(void *ctx, Z80Reg8 dst, Z80Reg8 src);
    void (*ld_r_n)(void *ctx, Z80Reg8 dst, uint8_t imm8);
    void (*ld_a_mem)(void *ctx, uint16_t addr);
    void (*ld_mem_a)(void *ctx, uint16_t addr);
    void (*ld_a_ind_rr)(void *ctx, Z80Reg16 rr);
    void (*ld_ind_rr_a)(void *ctx, Z80Reg16 rr);
    void (*ld_r_idx)(void *ctx, bool is_iy, Z80Reg8 dst, int8_t disp);
    void (*ld_idx_r)(void *ctx, bool is_iy, int8_t disp, Z80Reg8 src);
    void (*alu_a_r)(void *ctx, Z80AluOp op, Z80Reg8 r);
    void (*alu_a_n)(void *ctx, Z80AluOp op, uint8_t imm8);
    void (*inc_r)(void *ctx, Z80Reg8 r);
    void (*dec_r)(void *ctx, Z80Reg8 r);
    void (*misc_a)(void *ctx, Z80MiscOp op);
    void (*cb_r)(void *ctx, Z80CbOp op, Z80Reg8 r);
    void (*bit_r)(void *ctx, uint8_t bit, Z80Reg8 r);

    void (*ld_rr_nn)(void *ctx, Z80Reg16 rr, uint16_t imm16);
    void (*ld_rr_sym)(void *ctx, Z80Reg16 rr, const char *sym, int64_t off);
    void (*ld_rr_jtab)(void *ctx, Z80Reg16 rr, uint32_t jtid);
    void (*ld_rr_mem)(void *ctx, Z80Reg16 rr, uint16_t addr);
    void (*ld_mem_rr)(void *ctx, uint16_t addr, Z80Reg16 rr);
    void (*add_hl_rr)(void *ctx, Z80Reg16 rr);
    void (*sbc_hl_rr)(void *ctx, Z80Reg16 rr);
    void (*add_ix_sp)(void *ctx);
    void (*inc_rr)(void *ctx, Z80Reg16 rr);
    void (*dec_rr)(void *ctx, Z80Reg16 rr);
    void (*push_rr)(void *ctx, Z80Reg16 rr);
    void (*pop_rr)(void *ctx, Z80Reg16 rr);
    void (*ex_de_hl)(void *ctx);
    void (*ld_sp_hl)(void *ctx);
    void (*ld_sp_ix)(void *ctx);

    void (*br_blk)(void *ctx, Z80Cond cc, uint32_t target_b);
    void (*call_sym)(void *ctx, const char *sym);
    void (*jp_hl)(void *ctx);
    void (*ret)(void *ctx);
    void (*halt)(void *ctx);
    void (*di)(void *ctx);
    void (*ei)(void *ctx);
    void (*ld_a_i)(void *ctx);

    uint32_t (*alloc_local)(void *ctx);
    void (*def_local)(void *ctx, uint32_t lid);
    void (*jr_local)(void *ctx, Z80Cond cc, uint32_t lid);
    void (*jp_local)(void *ctx, Z80Cond cc, uint32_t lid);
} Z80LowSink;

/* Shared MIR instruction lowering implemented once in z80_asm.c and called by both emitters. */
bool pir_z80_emit_mir_inst(const Z80LowSink *s, const MFunc *mf, const uint32_t *blk_redir,
                           const MInst *ins, bool invert_br, uint32_t inv_tgt_blk);

static inline bool z80_is_ram_reg(MPReg r) {
    return r >= Z80_R2 && r <= Z80_T2;
}

static inline uint16_t z80_ram_addr(MPReg r) {
    return (uint16_t)(Z80_REG_RAM_BASE + ((uint32_t)r - (uint32_t)Z80_R2) * 2u);
}

static inline MCond z80_inv_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LE: return MCOND_GT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_LS: return MCOND_HI;
        case MCOND_HI: return MCOND_LS;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
}

/* Normalize immediate comparison `lhs <cc> imm` into {EQ, NE, LT, GE, CC, CS}. */
static inline Z80CmpKind z80_norm_cmp_imm(MCond cc, uint8_t w, uint16_t raw_imm,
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
            return Z80_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return Z80_CMP_ALWAYS_FALSE;
            return Z80_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return Z80_CMP_ALWAYS_TRUE;
            return Z80_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return Z80_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return Z80_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return Z80_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return Z80_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return Z80_CMP_ALWAYS_FALSE;
            return Z80_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return Z80_CMP_ALWAYS_TRUE;
            return Z80_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return Z80_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc  = MCOND_NE;
                *out_imm = 0u;
                return Z80_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return Z80_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return Z80_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc  = MCOND_EQ;
                *out_imm = 0u;
                return Z80_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return Z80_CMP_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return Z80_CMP_NORMAL;
    }
    return Z80_CMP_NORMAL;
}

typedef struct {
    uint32_t last_idx;
    uint32_t prev_idx;
    bool     skip_last_jmp;
    bool     invert_br;
    uint32_t inv_tgt_blk;
} Z80TailPlan;

static inline void z80_find_tail_insts(const MBlock *blk,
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

static inline Z80TailPlan z80_plan_block_tail(const MBlock *blk,
                                              const uint32_t *blk_redir,
                                              uint32_t next_b,
                                              uint32_t nb) {
    Z80TailPlan p;
    p.last_idx      = UINT32_MAX;
    p.prev_idx      = UINT32_MAX;
    p.skip_last_jmp = false;
    p.invert_br     = false;
    p.inv_tgt_blk   = UINT32_MAX;

    z80_find_tail_insts(blk, &p.last_idx, &p.prev_idx);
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

/* Tight yet strictly conservative upper-bound byte estimate per MIR instruction for JR range safety. */
static inline uint32_t z80_est_inst_bytes(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:         return 1u;
        case MI_AVR_TRAP:        return 11u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_PUSH:
        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            if (r == Z80_R0 || r == Z80_R1) return 1u;
            if (r == Z80_FP) return 2u;
            return 4u;
        }
        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            if (d == Z80_R0 || d == Z80_R1) return (ins->width == 1u) ? 2u : 3u;
            return (ins->width == 1u) ? 5u : 6u;
        }
        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            return (d == Z80_R0 || d == Z80_R1) ? 3u : 6u;
        }
        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (d == a) return 0u;
            if ((d == Z80_R0 && a == Z80_R1) || (d == Z80_R1 && a == Z80_R0)) return 2u;
            if (d == Z80_R0 || d == Z80_R1 || a == Z80_R0 || a == Z80_R1) return 4u;
            return 6u;
        }
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:      return 7u;
        case MI_AVR_ADJ_SP:      return 5u;
        case MI_AVR_ICALL:       return 6u;
        case MI_AVR_ZEXT8:       return 7u;
        case MI_AVR_SEXT8:       return 10u;
        case MI_AVR_LD:
        case MI_AVR_ST:          return 22u;
        case MI_AVR_ADD: {
            MPReg a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) return 10u;
            if (a == Z80_R0 || a == Z80_R1 || b == Z80_R0 || b == Z80_R1) return 7u;
            return 18u;
        }
        case MI_AVR_SUB: {
            MPReg b = ins->ops[2].u.preg;
            if (ins->width == 1u) return 10u;
            if (b == Z80_R0 || b == Z80_R1) return 9u;
            return 18u;
        }
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:         return (ins->width == 1u) ? 10u : 18u;
        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            int16_t simm = (int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) return 8u;
            if (d == a && (d == Z80_R0 || d == Z80_R1) && simm >= -3 && simm <= 3) return 3u;
            if (a == Z80_R0 || a == Z80_R1 || a == Z80_SP) return 7u;
            if (simm >= -5 && simm <= 5) return 11u;
            return 16u;
        }
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return (ins->width == 1u) ? 8u : 16u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 9u;
        case MI_AVR_BR_CMP:      return (ins->ops[1].kind == MOP_IMM) ? 20u : 26u;
        case MI_AVR_CMP_SET:     return 34u;
        case MI_AVR_SELECT:      return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 22u;
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 24u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 28u;
        case MI_AVR_ATOMIC_RMW:  return 80u;
        case MI_AVR_ATOMIC_CAS:  return 52u;
        case MI_AVR_SWITCH_TBL:  return 30u;
        default:                 return 32u;
    }
}

#endif /* PIR_BACKEND_Z80_COMMON_H */

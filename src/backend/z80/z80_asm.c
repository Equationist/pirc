/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Zilog Z80 (z80-unknown-elf) Shared MIR Lowering & Text Assembly Emitter.
 *
 * Register ABI:
 *   Z80_R0         = DE               (hardware 16-bit, caller-saved, arg/ret #0)
 *   Z80_R1         = BC               (hardware 16-bit, caller-saved, arg/ret #1)
 *   Z80_R2..Z80_R3 = 0xFF80..0xFF83   (direct RAM, caller-saved, arg/ret #2..#3)
 *   Z80_R4..Z80_R9 = 0xFF84..0xFF8F   (direct RAM, callee-saved allocatable)
 *   Z80_T0..Z80_T2 = 0xFF90..0xFF95   (direct RAM, caller-saved regalloc scratches)
 *   Z80_FP         = IX               (hardware frame pointer, callee-saved)
 *   Z80_SP         = SP               (hardware stack pointer)
 *   HL, A/F, IY    = dedicated hardware workhorses (never allocated, always free)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/z80/z80_common.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Shared MIR -> Z80 Low-Level Lowering Engine (used by z80_asm & z80_encode)
 * ========================================================================= */

static void load_r16_to_hl(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_D);
        s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_E);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_B);
        s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_C);
    } else if (r == Z80_FP) {
        s->push_rr(s->ctx, Z80_RR_IX);
        s->pop_rr(s->ctx, Z80_RR_HL);
    } else if (r == Z80_SP) {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, 0u);
        s->add_hl_rr(s->ctx, Z80_RR_SP);
    } else {
        s->ld_rr_mem(s->ctx, Z80_RR_HL, z80_ram_addr(r));
    }
}

static void store_hl_to_r16(const Z80LowSink *s, MPReg r, bool hl_dead) {
    if (r == Z80_R0) {
        if (hl_dead) {
            s->ex_de_hl(s->ctx);
        } else {
            s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_H);
            s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_L);
        }
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_B, Z80_R8_H);
        s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_L);
    } else if (r == Z80_FP) {
        s->push_rr(s->ctx, Z80_RR_HL);
        s->pop_rr(s->ctx, Z80_RR_IX);
    } else if (r == Z80_SP) {
        s->ld_sp_hl(s->ctx);
    } else {
        s->ld_mem_rr(s->ctx, z80_ram_addr(r), Z80_RR_HL);
    }
}

static void load_r8_lo_to_a(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_E);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_C);
    } else if (z80_is_ram_reg(r)) {
        s->ld_a_mem(s->ctx, z80_ram_addr(r));
    } else {
        load_r16_to_hl(s, r);
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
    }
}

static void load_r8_hi_to_a(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_D);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_B);
    } else if (z80_is_ram_reg(r)) {
        s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(r) + 1u));
    } else {
        load_r16_to_hl(s, r);
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
    }
}

static void store_a_to_r8_lo(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_A);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_A);
    } else {
        s->ld_mem_a(s->ctx, z80_ram_addr(r));
    }
}

static void store_a_to_r8_hi(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_A);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_B, Z80_R8_A);
    } else {
        s->ld_mem_a(s->ctx, (uint16_t)(z80_ram_addr(r) + 1u));
    }
}

static void store_a_zext16_to_r(const Z80LowSink *s, MPReg r) {
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_A);
        s->ld_r_n(s->ctx, Z80_R8_D, 0u);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_A);
        s->ld_r_n(s->ctx, Z80_R8_B, 0u);
    } else {
        s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
        s->ld_r_n(s->ctx, Z80_R8_H, 0u);
        s->ld_mem_rr(s->ctx, z80_ram_addr(r), Z80_RR_HL);
    }
}

static void emit_li_imm16(const Z80LowSink *s, MPReg dst, uint16_t val, uint8_t w) {
    if (w == 1u) {
        uint8_t lo = (uint8_t)(val & 0xFFu);
        if (dst == Z80_R0) {
            s->ld_r_n(s->ctx, Z80_R8_E, lo);
        } else if (dst == Z80_R1) {
            s->ld_r_n(s->ctx, Z80_R8_C, lo);
        } else {
            if (lo == 0u) s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_A);
            else          s->ld_r_n(s->ctx, Z80_R8_A, lo);
            s->ld_mem_a(s->ctx, z80_ram_addr(dst));
        }
        return;
    }
    if (dst == Z80_R0) {
        s->ld_rr_nn(s->ctx, Z80_RR_DE, val);
    } else if (dst == Z80_R1) {
        s->ld_rr_nn(s->ctx, Z80_RR_BC, val);
    } else if (dst == Z80_FP) {
        s->ld_rr_nn(s->ctx, Z80_RR_IX, val);
    } else if (dst == Z80_SP) {
        s->ld_rr_nn(s->ctx, Z80_RR_SP, val);
    } else {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, val);
        s->ld_mem_rr(s->ctx, z80_ram_addr(dst), Z80_RR_HL);
    }
}

static void emit_mov_reg(const Z80LowSink *s, MPReg dst, MPReg src, uint8_t w) {
    if (dst == src) return;
    if (w == 1u) {
        if (dst == Z80_R0 && src == Z80_R1) {
            s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_C);
            return;
        }
        if (dst == Z80_R1 && src == Z80_R0) {
            s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_E);
            return;
        }
        load_r8_lo_to_a(s, src);
        store_a_to_r8_lo(s, dst);
        return;
    }
    if (dst == Z80_R0 && src == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_B);
        s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_C);
    } else if (dst == Z80_R1 && src == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_B, Z80_R8_D);
        s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_E);
    } else if (dst == Z80_R0 && z80_is_ram_reg(src)) {
        s->ld_rr_mem(s->ctx, Z80_RR_DE, z80_ram_addr(src));
    } else if (dst == Z80_R1 && z80_is_ram_reg(src)) {
        s->ld_rr_mem(s->ctx, Z80_RR_BC, z80_ram_addr(src));
    } else if (z80_is_ram_reg(dst) && src == Z80_R0) {
        s->ld_mem_rr(s->ctx, z80_ram_addr(dst), Z80_RR_DE);
    } else if (z80_is_ram_reg(dst) && src == Z80_R1) {
        s->ld_mem_rr(s->ctx, z80_ram_addr(dst), Z80_RR_BC);
    } else {
        load_r16_to_hl(s, src);
        store_hl_to_r16(s, dst, true);
    }
}

/* Add 16-bit immediate to HL using only HL and A/F (preserves DE, BC, IX, IY, SP). */
static void add_imm16_to_hl(const Z80LowSink *s, uint16_t imm) {
    if (imm == 0u) return;
    int16_t simm = (int16_t)imm;
    if (simm >= 1 && simm <= 5) {
        for (int16_t i = 0; i < simm; ++i) s->inc_rr(s->ctx, Z80_RR_HL);
        return;
    }
    if (simm <= -1 && simm >= -5) {
        for (int16_t i = 0; i < -simm; ++i) s->dec_rr(s->ctx, Z80_RR_HL);
        return;
    }
    uint8_t lo = (uint8_t)(imm & 0xFFu);
    uint8_t hi = (uint8_t)(imm >> 8u);
    if (lo == 0u) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
        s->alu_a_n(s->ctx, Z80_ALU_ADD, hi);
        s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_A);
        return;
    }
    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
    s->alu_a_n(s->ctx, Z80_ALU_ADD, lo);
    s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
    s->alu_a_n(s->ctx, Z80_ALU_ADC, hi);
    s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_A);
}

/* Compute effective address `base + disp` into HL without clobbering DE/BC/IX/SP. */
static void compute_ea_to_hl(const Z80LowSink *s, MPReg base, int16_t disp) {
    if (disp == 0) {
        load_r16_to_hl(s, base);
        return;
    }
    if (base == Z80_R0) {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, (uint16_t)disp);
        s->add_hl_rr(s->ctx, Z80_RR_DE);
    } else if (base == Z80_R1) {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, (uint16_t)disp);
        s->add_hl_rr(s->ctx, Z80_RR_BC);
    } else if (base == Z80_SP) {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, (uint16_t)disp);
        s->add_hl_rr(s->ctx, Z80_RR_SP);
    } else {
        load_r16_to_hl(s, base);
        add_imm16_to_hl(s, (uint16_t)disp);
    }
}

/* Perform 8-bit ALU on A with r's low byte (clobbers HL if r is RAM). */
static void alu8_a_with_r_lo(const Z80LowSink *s, Z80AluOp op, MPReg r) {
    if (r == Z80_R0) {
        s->alu_a_r(s->ctx, op, Z80_R8_E);
    } else if (r == Z80_R1) {
        s->alu_a_r(s->ctx, op, Z80_R8_C);
    } else {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, z80_ram_addr(r));
        s->alu_a_r(s->ctx, op, Z80_R8_MHL);
    }
}

/* Perform 16-bit byte-by-byte binary op (ADD/ADC, SUB/SBC, AND/AND, OR/OR, XOR/XOR). */
static void emit_binop16_bytes(const Z80LowSink *s, Z80AluOp op_lo, Z80AluOp op_hi,
                               MPReg d, MPReg a, MPReg b) {
    if (b == Z80_R0 || b == Z80_R1) {
        Z80Reg8 blo = (b == Z80_R0) ? Z80_R8_E : Z80_R8_C;
        Z80Reg8 bhi = (b == Z80_R0) ? Z80_R8_D : Z80_R8_B;
        load_r8_lo_to_a(s, a);
        s->alu_a_r(s->ctx, op_lo, blo);
        store_a_to_r8_lo(s, d);
        load_r8_hi_to_a(s, a);
        s->alu_a_r(s->ctx, op_hi, bhi);
        store_a_to_r8_hi(s, d);
    } else {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, z80_ram_addr(b));
        load_r8_lo_to_a(s, a);
        s->alu_a_r(s->ctx, op_lo, Z80_R8_MHL);
        store_a_to_r8_lo(s, d);
        s->inc_rr(s->ctx, Z80_RR_HL);
        load_r8_hi_to_a(s, a);
        s->alu_a_r(s->ctx, op_hi, Z80_R8_MHL);
        store_a_to_r8_hi(s, d);
    }
}

/* After SUB/SBC leaving high result byte in A and flags (S, P/V) set:
 * make bit 7 of A and the S flag equal to (old_S ^ V). */
static void emit_fix_signed_ovf(const Z80LowSink *s) {
    uint32_t no_ovf = s->alloc_local(s->ctx);
    s->jp_local(s->ctx, Z80_CC_PO, no_ovf);
    s->alu_a_n(s->ctx, Z80_ALU_XOR, 0x80u);
    s->def_local(s->ctx, no_ovf);
}

/* Compute 16-bit subtraction flags (a - b) for CC/CS/LT/GE; leaves high diff byte in A
 * with exact C (unsigned borrow), S (sign), and P/V (16-bit signed overflow). */
static void emit_sub16_flags_rr(const Z80LowSink *s, MPReg a, MPReg b) {
    if (b == Z80_R0 || b == Z80_R1) {
        load_r16_to_hl(s, a);
        s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A); /* clear carry */
        s->sbc_hl_rr(s->ctx, (b == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);    /* preserves all flags! */
    } else {
        s->ld_rr_nn(s->ctx, Z80_RR_HL, z80_ram_addr(b));
        load_r8_lo_to_a(s, a);
        s->alu_a_r(s->ctx, Z80_ALU_SUB, Z80_R8_MHL);
        s->inc_rr(s->ctx, Z80_RR_HL);
        load_r8_hi_to_a(s, a);
        s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_MHL);
    }
}

/* Compute 16-bit subtraction flags (a - imm16) for CC/CS/LT/GE; leaves high diff byte in A. */
static void emit_sub16_flags_imm(const Z80LowSink *s, MPReg a, uint16_t imm) {
    load_r8_lo_to_a(s, a);
    s->alu_a_n(s->ctx, Z80_ALU_SUB, (uint8_t)(imm & 0xFFu));
    load_r8_hi_to_a(s, a);
    s->alu_a_n(s->ctx, Z80_ALU_SBC, (uint8_t)(imm >> 8u));
}

static void emit_br_zero(const Z80LowSink *s, MPReg r, uint8_t w, bool br_if_nz, uint32_t target_b) {
    Z80Cond zcc = br_if_nz ? Z80_CC_NZ : Z80_CC_Z;
    if (w == 1u) {
        load_r8_lo_to_a(s, r);
        s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
        s->br_blk(s->ctx, zcc, target_b);
        return;
    }
    if (r == Z80_R0) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_E);
        s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_D);
    } else if (r == Z80_R1) {
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_C);
        s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_B);
    } else {
        load_r16_to_hl(s, r);
        s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
        s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_H);
    }
    s->br_blk(s->ctx, zcc, target_b);
}

static void emit_br_cmp_imm(const Z80LowSink *s, MPReg lhs, uint16_t raw_imm,
                            MCond raw_cc, uint8_t w, uint32_t target_b) {
    MCond cc;
    uint16_t imm;
    Z80CmpKind kind = z80_norm_cmp_imm(raw_cc, w, raw_imm, &cc, &imm);
    if (kind == Z80_CMP_ALWAYS_TRUE) {
        s->br_blk(s->ctx, Z80_CC_AL, target_b);
        return;
    }
    if (kind == Z80_CMP_ALWAYS_FALSE) {
        return;
    }

    /* Fast compare against zero for EQ / NE / LT / GE! */
    if (imm == 0u) {
        if (cc == MCOND_EQ || cc == MCOND_NE) {
            emit_br_zero(s, lhs, w, (cc == MCOND_NE), target_b);
            return;
        }
        if (cc == MCOND_LT || cc == MCOND_GE) {
            Z80Cond bit_cc = (cc == MCOND_LT) ? Z80_CC_NZ : Z80_CC_Z;
            if (lhs == Z80_R0) {
                s->bit_r(s->ctx, 7u, (w == 1u) ? Z80_R8_E : Z80_R8_D);
                s->br_blk(s->ctx, bit_cc, target_b);
                return;
            }
            if (lhs == Z80_R1) {
                s->bit_r(s->ctx, 7u, (w == 1u) ? Z80_R8_C : Z80_R8_B);
                s->br_blk(s->ctx, bit_cc, target_b);
                return;
            }
            if (w == 1u) load_r8_lo_to_a(s, lhs);
            else         load_r8_hi_to_a(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
            s->br_blk(s->ctx, (cc == MCOND_LT) ? Z80_CC_M : Z80_CC_P, target_b);
            return;
        }
    }

    if (w == 1u) {
        uint8_t imm8 = (uint8_t)(imm & 0xFFu);
        load_r8_lo_to_a(s, lhs);
        if (cc == MCOND_LT || cc == MCOND_GE) {
            /* Signed immediate: (lhs ^ 0x80) <u (imm8 ^ 0x80) -> allows 2-byte JR C/NC! */
            s->alu_a_n(s->ctx, Z80_ALU_XOR, 0x80u);
            s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm8 ^ 0x80u));
            s->br_blk(s->ctx, (cc == MCOND_LT) ? Z80_CC_C : Z80_CC_NC, target_b);
            return;
        }
        s->alu_a_n(s->ctx, Z80_ALU_CP, imm8);
        Z80Cond zcc = (cc == MCOND_EQ) ? Z80_CC_Z
                    : (cc == MCOND_NE) ? Z80_CC_NZ
                    : (cc == MCOND_CC) ? Z80_CC_C : Z80_CC_NC;
        s->br_blk(s->ctx, zcc, target_b);
        return;
    }

    /* 16-bit immediate comparison */
    if (cc == MCOND_EQ) {
        uint32_t skip = s->alloc_local(s->ctx);
        load_r8_lo_to_a(s, lhs);
        s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm & 0xFFu));
        s->jr_local(s->ctx, Z80_CC_NZ, skip);
        load_r8_hi_to_a(s, lhs);
        s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm >> 8u));
        s->br_blk(s->ctx, Z80_CC_Z, target_b);
        s->def_local(s->ctx, skip);
        return;
    }
    if (cc == MCOND_NE) {
        load_r8_lo_to_a(s, lhs);
        s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm & 0xFFu));
        s->br_blk(s->ctx, Z80_CC_NZ, target_b);
        load_r8_hi_to_a(s, lhs);
        s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm >> 8u));
        s->br_blk(s->ctx, Z80_CC_NZ, target_b);
        return;
    }
    emit_sub16_flags_imm(s, lhs, imm);
    if (cc == MCOND_CC || cc == MCOND_CS) {
        s->br_blk(s->ctx, (cc == MCOND_CC) ? Z80_CC_C : Z80_CC_NC, target_b);
        return;
    }
    emit_fix_signed_ovf(s);
    s->br_blk(s->ctx, (cc == MCOND_LT) ? Z80_CC_M : Z80_CC_P, target_b);
}

static void emit_br_cmp_rr(const Z80LowSink *s, MPReg lhs, MPReg rhs,
                           MCond cc, uint8_t w, uint32_t target_b) {
    /* Reduce GT/LE/HI/LS by swapping operands. */
    if (cc == MCOND_GT)      { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_LT; }
    else if (cc == MCOND_LE) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_GE; }
    else if (cc == MCOND_HI) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CC; }
    else if (cc == MCOND_LS) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CS; }

    if (w == 1u) {
        load_r8_lo_to_a(s, lhs);
        if (cc == MCOND_LT || cc == MCOND_GE) {
            alu8_a_with_r_lo(s, Z80_ALU_SUB, rhs);
            emit_fix_signed_ovf(s);
            s->br_blk(s->ctx, (cc == MCOND_LT) ? Z80_CC_M : Z80_CC_P, target_b);
            return;
        }
        alu8_a_with_r_lo(s, Z80_ALU_CP, rhs);
        Z80Cond zcc = (cc == MCOND_EQ) ? Z80_CC_Z
                    : (cc == MCOND_NE) ? Z80_CC_NZ
                    : (cc == MCOND_CC) ? Z80_CC_C : Z80_CC_NC;
        s->br_blk(s->ctx, zcc, target_b);
        return;
    }

    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (rhs == Z80_R0 || rhs == Z80_R1) {
            load_r16_to_hl(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
            s->sbc_hl_rr(s->ctx, (rhs == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
            s->br_blk(s->ctx, (cc == MCOND_EQ) ? Z80_CC_Z : Z80_CC_NZ, target_b);
            return;
        }
        if (lhs == Z80_R0 || lhs == Z80_R1) {
            load_r16_to_hl(s, rhs);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
            s->sbc_hl_rr(s->ctx, (lhs == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
            s->br_blk(s->ctx, (cc == MCOND_EQ) ? Z80_CC_Z : Z80_CC_NZ, target_b);
            return;
        }
        /* Both RAM: byte-by-byte CP */
        s->ld_rr_nn(s->ctx, Z80_RR_HL, z80_ram_addr(rhs));
        if (cc == MCOND_NE) {
            load_r8_lo_to_a(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_MHL);
            s->br_blk(s->ctx, Z80_CC_NZ, target_b);
            s->inc_rr(s->ctx, Z80_RR_HL);
            load_r8_hi_to_a(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_MHL);
            s->br_blk(s->ctx, Z80_CC_NZ, target_b);
        } else {
            uint32_t skip = s->alloc_local(s->ctx);
            load_r8_lo_to_a(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_MHL);
            s->jr_local(s->ctx, Z80_CC_NZ, skip);
            s->inc_rr(s->ctx, Z80_RR_HL);
            load_r8_hi_to_a(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_MHL);
            s->br_blk(s->ctx, Z80_CC_Z, target_b);
            s->def_local(s->ctx, skip);
        }
        return;
    }

    emit_sub16_flags_rr(s, lhs, rhs);
    if (cc == MCOND_CC || cc == MCOND_CS) {
        s->br_blk(s->ctx, (cc == MCOND_CC) ? Z80_CC_C : Z80_CC_NC, target_b);
        return;
    }
    emit_fix_signed_ovf(s);
    s->br_blk(s->ctx, (cc == MCOND_LT) ? Z80_CC_M : Z80_CC_P, target_b);
}

/* Convert A == 0 / A != 0 into A = 0 or 1 branchlessly. */
static void emit_a_zero_to_bool(const Z80LowSink *s, bool want_eq) {
    if (want_eq) {
        s->alu_a_n(s->ctx, Z80_ALU_SUB, 1u);
    } else {
        s->alu_a_n(s->ctx, Z80_ALU_ADD, 0xFFu);
    }
    s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
    s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
}

/* Convert Carry flag into A = 0 or 1 branchlessly. */
static void emit_carry_to_bool(const Z80LowSink *s, bool want_c) {
    if (!want_c) s->misc_a(s->ctx, Z80_MISC_CCF);
    s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
    s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
}

static void emit_cmp_set(const Z80LowSink *s, const MInst *ins) {
    MPReg dst = ins->ops[0].u.preg;
    MPReg lhs = ins->ops[1].u.preg;
    MCond raw_cc = ins->ops[3].u.cond;
    uint8_t w = (ins->width == 1u) ? 1u : 2u;

    if (ins->ops[2].kind == MOP_IMM) {
        MCond cc;
        uint16_t imm;
        Z80CmpKind kind = z80_norm_cmp_imm(raw_cc, w, (uint16_t)ins->ops[2].u.imm, &cc, &imm);
        if (kind == Z80_CMP_ALWAYS_TRUE) {
            emit_li_imm16(s, dst, 1u, 2u);
            return;
        }
        if (kind == Z80_CMP_ALWAYS_FALSE) {
            emit_li_imm16(s, dst, 0u, 2u);
            return;
        }
        if (imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
            if (w == 1u) load_r8_lo_to_a(s, lhs);
            else         load_r8_hi_to_a(s, lhs);
            if (cc == MCOND_GE) s->misc_a(s->ctx, Z80_MISC_CPL);
            s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
            store_a_zext16_to_r(s, dst);
            return;
        }
        if (w == 1u) {
            uint8_t imm8 = (uint8_t)(imm & 0xFFu);
            load_r8_lo_to_a(s, lhs);
            if (cc == MCOND_EQ || cc == MCOND_NE) {
                if (imm8 != 0u) s->alu_a_n(s->ctx, Z80_ALU_XOR, imm8);
                emit_a_zero_to_bool(s, cc == MCOND_EQ);
                store_a_zext16_to_r(s, dst);
                return;
            }
            if (cc == MCOND_LT || cc == MCOND_GE) {
                s->alu_a_n(s->ctx, Z80_ALU_XOR, 0x80u);
                s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)(imm8 ^ 0x80u));
                emit_carry_to_bool(s, cc == MCOND_LT);
                store_a_zext16_to_r(s, dst);
                return;
            }
            s->alu_a_n(s->ctx, Z80_ALU_CP, imm8);
            emit_carry_to_bool(s, cc == MCOND_CC);
            store_a_zext16_to_r(s, dst);
            return;
        }
        if (cc == MCOND_EQ || cc == MCOND_NE) {
            uint8_t lo = (uint8_t)(imm & 0xFFu);
            uint8_t hi = (uint8_t)(imm >> 8u);
            if (imm == 0u) {
                if (lhs == Z80_R0) {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_E);
                    s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_D);
                } else if (lhs == Z80_R1) {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_C);
                    s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_B);
                } else {
                    load_r16_to_hl(s, lhs);
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
                    s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_H);
                }
            } else {
                load_r16_to_hl(s, lhs);
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
                if (lo != 0u) {
                    s->alu_a_n(s->ctx, Z80_ALU_XOR, lo);
                    s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
                }
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
                if (hi != 0u) s->alu_a_n(s->ctx, Z80_ALU_XOR, hi);
                s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_L);
            }
            emit_a_zero_to_bool(s, cc == MCOND_EQ);
            store_a_zext16_to_r(s, dst);
            return;
        }
        emit_sub16_flags_imm(s, lhs, imm);
        if (cc == MCOND_CC || cc == MCOND_CS) {
            emit_carry_to_bool(s, cc == MCOND_CC);
        } else {
            emit_fix_signed_ovf(s);
            if (cc == MCOND_GE) s->misc_a(s->ctx, Z80_MISC_CPL);
            s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
        }
        store_a_zext16_to_r(s, dst);
        return;
    }

    /* Register-register CMP_SET */
    MPReg rhs = ins->ops[2].u.preg;
    MCond cc = raw_cc;
    if (cc == MCOND_GT)      { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_LT; }
    else if (cc == MCOND_LE) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_GE; }
    else if (cc == MCOND_HI) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CC; }
    else if (cc == MCOND_LS) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CS; }

    if (w == 1u) {
        load_r8_lo_to_a(s, lhs);
        if (cc == MCOND_EQ || cc == MCOND_NE) {
            alu8_a_with_r_lo(s, Z80_ALU_SUB, rhs);
            emit_a_zero_to_bool(s, cc == MCOND_EQ);
        } else if (cc == MCOND_CC || cc == MCOND_CS) {
            alu8_a_with_r_lo(s, Z80_ALU_CP, rhs);
            emit_carry_to_bool(s, cc == MCOND_CC);
        } else {
            alu8_a_with_r_lo(s, Z80_ALU_SUB, rhs);
            emit_fix_signed_ovf(s);
            if (cc == MCOND_GE) s->misc_a(s->ctx, Z80_MISC_CPL);
            s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
        }
        store_a_zext16_to_r(s, dst);
        return;
    }

    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (rhs == Z80_R0 || rhs == Z80_R1) {
            load_r16_to_hl(s, lhs);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
            s->sbc_hl_rr(s->ctx, (rhs == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
            s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_H);
        } else {
            load_r16_to_hl(s, lhs);
            s->ld_a_mem(s->ctx, z80_ram_addr(rhs));
            s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_L);
            s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
            s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(rhs) + 1u));
            s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_H);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_L);
        }
        emit_a_zero_to_bool(s, cc == MCOND_EQ);
        store_a_zext16_to_r(s, dst);
        return;
    }

    emit_sub16_flags_rr(s, lhs, rhs);
    if (cc == MCOND_CC || cc == MCOND_CS) {
        emit_carry_to_bool(s, cc == MCOND_CC);
    } else {
        emit_fix_signed_ovf(s);
        if (cc == MCOND_GE) s->misc_a(s->ctx, Z80_MISC_CPL);
        s->misc_a(s->ctx, Z80_MISC_RLCA);
        s->alu_a_n(s->ctx, Z80_ALU_AND, 1u);
    }
    store_a_zext16_to_r(s, dst);
}

static void emit_shift8_in_a(const Z80LowSink *s, MOpcode op, uint32_t sh) {
    if (sh == 0u) return;
    if (op == MI_AVR_SHLI) {
        if (sh <= 4u) {
            for (uint32_t i = 0u; i < sh; ++i) s->alu_a_r(s->ctx, Z80_ALU_ADD, Z80_R8_A);
        } else {
            for (uint32_t i = 0u; i < 8u - sh; ++i) s->misc_a(s->ctx, Z80_MISC_RRCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, (uint8_t)(0xFFu << sh));
        }
    } else if (op == MI_AVR_SHRI) {
        if (sh <= 3u) {
            for (uint32_t i = 0u; i < sh; ++i) s->cb_r(s->ctx, Z80_CB_SRL, Z80_R8_A);
        } else if (sh == 4u) {
            for (uint32_t i = 0u; i < 4u; ++i) s->misc_a(s->ctx, Z80_MISC_RRCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, 0x0Fu);
        } else {
            for (uint32_t i = 0u; i < 8u - sh; ++i) s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_n(s->ctx, Z80_ALU_AND, (uint8_t)(0xFFu >> sh));
        }
    } else { /* MI_AVR_SARI */
        if (sh == 7u) {
            s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
        } else {
            for (uint32_t i = 0u; i < sh; ++i) s->cb_r(s->ctx, Z80_CB_SRA, Z80_R8_A);
        }
    }
}

static void emit_atomic_enter(const Z80LowSink *s) {
    s->ld_a_i(s->ctx);
    s->push_rr(s->ctx, Z80_RR_AF);
    s->di(s->ctx);
}

static void emit_atomic_leave(const Z80LowSink *s) {
    uint32_t skip_ei = s->alloc_local(s->ctx);
    s->pop_rr(s->ctx, Z80_RR_AF);
    s->jp_local(s->ctx, Z80_CC_PO, skip_ei);
    s->ei(s->ctx);
    s->def_local(s->ctx, skip_ei);
}

bool pir_z80_emit_mir_inst(const Z80LowSink *s, const MFunc *mf, const uint32_t *blk_redir,
                           const MInst *ins, bool invert_br, uint32_t inv_tgt_blk) {
    uint8_t w = (ins->width == 1u) ? 1u : 2u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_AVR_LI:
            emit_li_imm16(s, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm, w);
            return true;

        case MI_AVR_MOV:
            emit_mov_reg(s, ins->ops[0].u.preg, ins->ops[1].u.preg, 2u);
            return true;

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (d == Z80_R0) {
                s->ld_rr_sym(s->ctx, Z80_RR_DE, sym, off);
            } else if (d == Z80_R1) {
                s->ld_rr_sym(s->ctx, Z80_RR_BC, sym, off);
            } else {
                s->ld_rr_sym(s->ctx, Z80_RR_HL, sym, off);
                store_hl_to_r16(s, d, true);
            }
            return true;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            if (d == a) {
                if (d == Z80_R0) {
                    s->ld_r_n(s->ctx, Z80_R8_D, 0u);
                } else if (d == Z80_R1) {
                    s->ld_r_n(s->ctx, Z80_R8_B, 0u);
                } else {
                    s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_A);
                    s->ld_mem_a(s->ctx, (uint16_t)(z80_ram_addr(d) + 1u));
                }
            } else {
                load_r8_lo_to_a(s, a);
                store_a_zext16_to_r(s, d);
            }
            return true;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            load_r8_lo_to_a(s, a);
            if (d != a) store_a_to_r8_lo(s, d);
            s->misc_a(s->ctx, Z80_MISC_RLCA);
            s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
            store_a_to_r8_hi(s, d);
            return true;
        }

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            if (r == Z80_R0)      s->push_rr(s->ctx, Z80_RR_DE);
            else if (r == Z80_R1) s->push_rr(s->ctx, Z80_RR_BC);
            else if (r == Z80_FP) s->push_rr(s->ctx, Z80_RR_IX);
            else {
                load_r16_to_hl(s, r);
                s->push_rr(s->ctx, Z80_RR_HL);
            }
            return true;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            if (r == Z80_R0)      s->pop_rr(s->ctx, Z80_RR_DE);
            else if (r == Z80_R1) s->pop_rr(s->ctx, Z80_RR_BC);
            else if (r == Z80_FP) s->pop_rr(s->ctx, Z80_RR_IX);
            else {
                s->pop_rr(s->ctx, Z80_RR_HL);
                store_hl_to_r16(s, r, true);
            }
            return true;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            if (d == Z80_FP) {
                s->ld_rr_nn(s->ctx, Z80_RR_IX, 0u);
                s->add_ix_sp(s->ctx);
            } else {
                s->ld_rr_nn(s->ctx, Z80_RR_HL, 0u);
                s->add_hl_rr(s->ctx, Z80_RR_SP);
                store_hl_to_r16(s, d, true);
            }
            return true;
        }

        case MI_AVR_OUT_SP: {
            MPReg src = ins->ops[0].u.preg;
            if (src == Z80_FP) {
                s->ld_sp_ix(s->ctx);
            } else {
                load_r16_to_hl(s, src);
                s->ld_sp_hl(s->ctx);
            }
            return true;
        }

        case MI_AVR_ADJ_SP: {
            int16_t delta = (int16_t)ins->ops[0].u.imm;
            if (delta == 0) return true;
            if (delta == -2) {
                s->push_rr(s->ctx, Z80_RR_HL);
            } else if (delta == -4) {
                s->push_rr(s->ctx, Z80_RR_HL);
                s->push_rr(s->ctx, Z80_RR_HL);
            } else if (delta == 2) {
                s->pop_rr(s->ctx, Z80_RR_HL);
            } else if (delta == 4) {
                s->pop_rr(s->ctx, Z80_RR_HL);
                s->pop_rr(s->ctx, Z80_RR_HL);
            } else {
                s->ld_rr_nn(s->ctx, Z80_RR_HL, (uint16_t)delta);
                s->add_hl_rr(s->ctx, Z80_RR_SP);
                s->ld_sp_hl(s->ctx);
            }
            return true;
        }

        case MI_AVR_LD: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            bool is_s  = ins->is_signed;

            /* Fast direct (IX+d) indexed frame load! */
            if (base == Z80_FP && disp >= -128 && (int32_t)disp + (int32_t)w - 1 <= 127) {
                int8_t d8 = (int8_t)disp;
                if (w == 1u) {
                    if (is_s) {
                        s->ld_r_idx(s->ctx, false, Z80_R8_A, d8);
                        store_a_to_r8_lo(s, d);
                        s->misc_a(s->ctx, Z80_MISC_RLCA);
                        s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
                        store_a_to_r8_hi(s, d);
                    } else if (d == Z80_R0) {
                        s->ld_r_idx(s->ctx, false, Z80_R8_E, d8);
                    } else if (d == Z80_R1) {
                        s->ld_r_idx(s->ctx, false, Z80_R8_C, d8);
                    } else {
                        s->ld_r_idx(s->ctx, false, Z80_R8_A, d8);
                        s->ld_mem_a(s->ctx, z80_ram_addr(d));
                    }
                } else {
                    if (d == Z80_R0) {
                        s->ld_r_idx(s->ctx, false, Z80_R8_E, d8);
                        s->ld_r_idx(s->ctx, false, Z80_R8_D, (int8_t)(d8 + 1));
                    } else if (d == Z80_R1) {
                        s->ld_r_idx(s->ctx, false, Z80_R8_C, d8);
                        s->ld_r_idx(s->ctx, false, Z80_R8_B, (int8_t)(d8 + 1));
                    } else {
                        s->ld_r_idx(s->ctx, false, Z80_R8_L, d8);
                        s->ld_r_idx(s->ctx, false, Z80_R8_H, (int8_t)(d8 + 1));
                        store_hl_to_r16(s, d, true);
                    }
                }
                return true;
            }

            /* Fast 1-byte LD A, (DE)/(BC) for zero-disp byte load! */
            if (w == 1u && !is_s && disp == 0 && (base == Z80_R0 || base == Z80_R1)) {
                s->ld_a_ind_rr(s->ctx, (base == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                store_a_to_r8_lo(s, d);
                return true;
            }

            compute_ea_to_hl(s, base, disp);
            if (w == 1u) {
                if (is_s) {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                    store_a_to_r8_lo(s, d);
                    s->misc_a(s->ctx, Z80_MISC_RLCA);
                    s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
                    store_a_to_r8_hi(s, d);
                } else if (d == Z80_R0) {
                    s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_MHL);
                } else if (d == Z80_R1) {
                    s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_MHL);
                } else {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                    s->ld_mem_a(s->ctx, z80_ram_addr(d));
                }
            } else {
                if (d == Z80_R0) {
                    s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_MHL);
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_MHL);
                } else if (d == Z80_R1) {
                    s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_MHL);
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_r_r(s->ctx, Z80_R8_B, Z80_R8_MHL);
                } else {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                    s->ld_mem_a(s->ctx, z80_ram_addr(d));
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                    s->ld_mem_a(s->ctx, (uint16_t)(z80_ram_addr(d) + 1u));
                }
            }
            return true;
        }

        case MI_AVR_ST: {
            MPReg src  = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;

            /* Fast direct (IX+d) indexed frame store! */
            if (base == Z80_FP && disp >= -128 && (int32_t)disp + (int32_t)w - 1 <= 127) {
                int8_t d8 = (int8_t)disp;
                if (w == 1u) {
                    if (src == Z80_R0) {
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_E);
                    } else if (src == Z80_R1) {
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_C);
                    } else {
                        load_r8_lo_to_a(s, src);
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_A);
                    }
                } else {
                    if (src == Z80_R0) {
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_E);
                        s->ld_idx_r(s->ctx, false, (int8_t)(d8 + 1), Z80_R8_D);
                    } else if (src == Z80_R1) {
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_C);
                        s->ld_idx_r(s->ctx, false, (int8_t)(d8 + 1), Z80_R8_B);
                    } else {
                        load_r16_to_hl(s, src);
                        s->ld_idx_r(s->ctx, false, d8, Z80_R8_L);
                        s->ld_idx_r(s->ctx, false, (int8_t)(d8 + 1), Z80_R8_H);
                    }
                }
                return true;
            }

            /* Fast 1-byte LD (DE)/(BC), A for zero-disp byte store! */
            if (w == 1u && disp == 0 && (base == Z80_R0 || base == Z80_R1)) {
                load_r8_lo_to_a(s, src);
                s->ld_ind_rr_a(s->ctx, (base == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                return true;
            }

            /* Defensive: if src is SP or FP (non-RAM HW special reg), spill to RT_TMP first. */
            if (src == Z80_SP || src == Z80_FP) {
                load_r16_to_hl(s, src);
                s->ld_mem_rr(s->ctx, Z80_RT_TMP_ADDR, Z80_RR_HL);
                compute_ea_to_hl(s, base, disp);
                s->ld_a_mem(s->ctx, Z80_RT_TMP_ADDR);
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                if (w == 2u) {
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_a_mem(s->ctx, (uint16_t)(Z80_RT_TMP_ADDR + 1u));
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                }
                return true;
            }

            compute_ea_to_hl(s, base, disp);
            if (w == 1u) {
                if (src == Z80_R0) {
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_E);
                } else if (src == Z80_R1) {
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_C);
                } else {
                    s->ld_a_mem(s->ctx, z80_ram_addr(src));
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                }
            } else {
                if (src == Z80_R0) {
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_E);
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_D);
                } else if (src == Z80_R1) {
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_C);
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_B);
                } else {
                    s->ld_a_mem(s->ctx, z80_ram_addr(src));
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                    s->inc_rr(s->ctx, Z80_RR_HL);
                    s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(src) + 1u));
                    s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                }
            }
            return true;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (w == 1u) {
                load_r8_lo_to_a(s, a);
                alu8_a_with_r_lo(s, Z80_ALU_ADD, b);
                store_a_to_r8_lo(s, d);
                return true;
            }
            if (a == b) {
                load_r16_to_hl(s, a);
                s->add_hl_rr(s->ctx, Z80_RR_HL);
                store_hl_to_r16(s, d, true);
                return true;
            }
            if (b == Z80_R0 || b == Z80_R1) {
                load_r16_to_hl(s, a);
                s->add_hl_rr(s->ctx, (b == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                store_hl_to_r16(s, d, true);
                return true;
            }
            if (a == Z80_R0 || a == Z80_R1) {
                load_r16_to_hl(s, b);
                s->add_hl_rr(s->ctx, (a == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                store_hl_to_r16(s, d, true);
                return true;
            }
            emit_binop16_bytes(s, Z80_ALU_ADD, Z80_ALU_ADC, d, a, b);
            return true;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (a == b) {
                emit_li_imm16(s, d, 0u, w);
                return true;
            }
            if (w == 1u) {
                load_r8_lo_to_a(s, a);
                alu8_a_with_r_lo(s, Z80_ALU_SUB, b);
                store_a_to_r8_lo(s, d);
                return true;
            }
            if (b == Z80_R0 || b == Z80_R1) {
                load_r16_to_hl(s, a);
                s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
                s->sbc_hl_rr(s->ctx, (b == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                store_hl_to_r16(s, d, true);
                return true;
            }
            emit_binop16_bytes(s, Z80_ALU_SUB, Z80_ALU_SBC, d, a, b);
            return true;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (w == 1u) {
                uint8_t imm8 = (uint8_t)(imm & 0xFFu);
                if (imm8 == 0u) {
                    emit_mov_reg(s, d, a, 1u);
                    return true;
                }
                if (d == a && (d == Z80_R0 || d == Z80_R1)) {
                    Z80Reg8 rlo = (d == Z80_R0) ? Z80_R8_E : Z80_R8_C;
                    if (imm8 == 1u)    { s->inc_r(s->ctx, rlo); return true; }
                    if (imm8 == 0xFFu) { s->dec_r(s->ctx, rlo); return true; }
                }
                load_r8_lo_to_a(s, a);
                s->alu_a_n(s->ctx, Z80_ALU_ADD, imm8);
                store_a_to_r8_lo(s, d);
                return true;
            }
            if (imm == 0u) {
                emit_mov_reg(s, d, a, 2u);
                return true;
            }
            int16_t simm = (int16_t)imm;
            if (d == a && (d == Z80_R0 || d == Z80_R1 || d == Z80_FP)) {
                Z80Reg16 rr = (d == Z80_R0) ? Z80_RR_DE : (d == Z80_R1) ? Z80_RR_BC : Z80_RR_IX;
                if (simm >= 1 && simm <= 3) {
                    for (int16_t i = 0; i < simm; ++i) s->inc_rr(s->ctx, rr);
                    return true;
                }
                if (simm <= -1 && simm >= -3) {
                    for (int16_t i = 0; i < -simm; ++i) s->dec_rr(s->ctx, rr);
                    return true;
                }
            }
            if (a == Z80_R0 || a == Z80_R1 || a == Z80_SP) {
                Z80Reg16 rr = (a == Z80_R0) ? Z80_RR_DE : (a == Z80_R1) ? Z80_RR_BC : Z80_RR_SP;
                s->ld_rr_nn(s->ctx, Z80_RR_HL, imm);
                s->add_hl_rr(s->ctx, rr);
                store_hl_to_r16(s, d, true);
                return true;
            }
            load_r16_to_hl(s, a);
            add_imm16_to_hl(s, imm);
            store_hl_to_r16(s, d, true);
            return true;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            Z80AluOp aop = (ins->op == MI_AVR_AND) ? Z80_ALU_AND
                         : (ins->op == MI_AVR_OR)  ? Z80_ALU_OR : Z80_ALU_XOR;
            if (w == 1u) {
                load_r8_lo_to_a(s, a);
                alu8_a_with_r_lo(s, aop, b);
                store_a_to_r8_lo(s, d);
                return true;
            }
            if (b != Z80_R0 && b != Z80_R1 && (a == Z80_R0 || a == Z80_R1)) {
                MPReg t = a; a = b; b = t;
            }
            emit_binop16_bytes(s, aop, aop, d, a, b);
            return true;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            Z80AluOp aop = (ins->op == MI_AVR_ANDI) ? Z80_ALU_AND
                         : (ins->op == MI_AVR_ORI)  ? Z80_ALU_OR : Z80_ALU_XOR;
            uint8_t lo = (uint8_t)(imm & 0xFFu);
            uint8_t hi = (uint8_t)(imm >> 8u);

            if (w == 1u) {
                if (ins->op == MI_AVR_ANDI && lo == 0u) {
                    emit_li_imm16(s, d, 0u, 1u);
                } else if ((ins->op == MI_AVR_ANDI && lo == 0xFFu) ||
                           (ins->op != MI_AVR_ANDI && lo == 0u)) {
                    emit_mov_reg(s, d, a, 1u);
                } else {
                    load_r8_lo_to_a(s, a);
                    s->alu_a_n(s->ctx, aop, lo);
                    store_a_to_r8_lo(s, d);
                }
                return true;
            }

            /* Low byte */
            if (ins->op == MI_AVR_ANDI && lo == 0u) {
                if (d == Z80_R0)      s->ld_r_n(s->ctx, Z80_R8_E, 0u);
                else if (d == Z80_R1) s->ld_r_n(s->ctx, Z80_R8_C, 0u);
                else { s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_A); s->ld_mem_a(s->ctx, z80_ram_addr(d)); }
            } else if ((ins->op == MI_AVR_ANDI && lo == 0xFFu) ||
                       (ins->op != MI_AVR_ANDI && lo == 0u)) {
                if (d != a) { load_r8_lo_to_a(s, a); store_a_to_r8_lo(s, d); }
            } else {
                load_r8_lo_to_a(s, a);
                s->alu_a_n(s->ctx, aop, lo);
                store_a_to_r8_lo(s, d);
            }
            /* High byte */
            if (ins->op == MI_AVR_ANDI && hi == 0u) {
                if (d == Z80_R0)      s->ld_r_n(s->ctx, Z80_R8_D, 0u);
                else if (d == Z80_R1) s->ld_r_n(s->ctx, Z80_R8_B, 0u);
                else { s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_A); s->ld_mem_a(s->ctx, (uint16_t)(z80_ram_addr(d) + 1u)); }
            } else if ((ins->op == MI_AVR_ANDI && hi == 0xFFu) ||
                       (ins->op != MI_AVR_ANDI && hi == 0u)) {
                if (d != a) { load_r8_hi_to_a(s, a); store_a_to_r8_hi(s, d); }
            } else {
                load_r8_hi_to_a(s, a);
                s->alu_a_n(s->ctx, aop, hi);
                store_a_to_r8_hi(s, d);
            }
            return true;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (sh == 0u) {
                emit_mov_reg(s, d, a, w);
                return true;
            }
            if (w == 1u) {
                load_r8_lo_to_a(s, a);
                emit_shift8_in_a(s, ins->op, sh);
                store_a_to_r8_lo(s, d);
                return true;
            }
            /* 16-bit constant shift */
            if (sh >= 8u) {
                uint32_t rem = sh - 8u;
                if (ins->op == MI_AVR_SHLI) {
                    load_r8_lo_to_a(s, a);
                    emit_shift8_in_a(s, MI_AVR_SHLI, rem);
                    store_a_to_r8_hi(s, d);
                    if (d == Z80_R0)      s->ld_r_n(s->ctx, Z80_R8_E, 0u);
                    else if (d == Z80_R1) s->ld_r_n(s->ctx, Z80_R8_C, 0u);
                    else { s->alu_a_r(s->ctx, Z80_ALU_XOR, Z80_R8_A); s->ld_mem_a(s->ctx, z80_ram_addr(d)); }
                } else if (ins->op == MI_AVR_SHRI) {
                    load_r8_hi_to_a(s, a);
                    emit_shift8_in_a(s, MI_AVR_SHRI, rem);
                    store_a_zext16_to_r(s, d);
                } else { /* MI_AVR_SARI */
                    load_r8_hi_to_a(s, a);
                    if (rem == 7u) {
                        s->misc_a(s->ctx, Z80_MISC_RLCA);
                        s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
                        store_a_to_r8_lo(s, d);
                        store_a_to_r8_hi(s, d);
                    } else {
                        emit_shift8_in_a(s, MI_AVR_SARI, rem);
                        store_a_to_r8_lo(s, d);
                        s->misc_a(s->ctx, Z80_MISC_RLCA);
                        s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_A);
                        store_a_to_r8_hi(s, d);
                    }
                }
                return true;
            }
            /* 16-bit shift by 1..7 */
            load_r16_to_hl(s, a);
            if (ins->op == MI_AVR_SHLI) {
                for (uint32_t i = 0u; i < sh; ++i) s->add_hl_rr(s->ctx, Z80_RR_HL);
            } else {
                Z80CbOp hi_op = (ins->op == MI_AVR_SHRI) ? Z80_CB_SRL : Z80_CB_SRA;
                if (sh <= 3u) {
                    for (uint32_t i = 0u; i < sh; ++i) {
                        s->cb_r(s->ctx, hi_op, Z80_R8_H);
                        s->cb_r(s->ctx, Z80_CB_RR, Z80_R8_L);
                    }
                } else {
                    uint32_t lp = s->alloc_local(s->ctx);
                    s->ld_r_n(s->ctx, Z80_R8_A, (uint8_t)sh);
                    s->def_local(s->ctx, lp);
                    s->cb_r(s->ctx, hi_op, Z80_R8_H);
                    s->cb_r(s->ctx, Z80_CB_RR, Z80_R8_L);
                    s->dec_r(s->ctx, Z80_R8_A);
                    s->jr_local(s->ctx, Z80_CC_NZ, lp);
                }
            }
            store_hl_to_r16(s, d, true);
            return true;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            uint32_t lp   = s->alloc_local(s->ctx);
            uint32_t done = s->alloc_local(s->ctx);

            if (w == 1u) {
                load_r8_lo_to_a(s, a);
                s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
                load_r8_lo_to_a(s, b);
                s->alu_a_n(s->ctx, Z80_ALU_AND, 7u);
                s->jr_local(s->ctx, Z80_CC_Z, done);
                s->def_local(s->ctx, lp);
                Z80CbOp cop = (ins->op == MI_AVR_SHL) ? Z80_CB_SLA
                            : (ins->op == MI_AVR_SHR) ? Z80_CB_SRL : Z80_CB_SRA;
                s->cb_r(s->ctx, cop, Z80_R8_L);
                s->dec_r(s->ctx, Z80_R8_A);
                s->jr_local(s->ctx, Z80_CC_NZ, lp);
                s->def_local(s->ctx, done);
                if (d == Z80_R0)      s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_L);
                else if (d == Z80_R1) s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_L);
                else {
                    s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
                    s->ld_mem_a(s->ctx, z80_ram_addr(d));
                }
                return true;
            }

            load_r16_to_hl(s, a);
            load_r8_lo_to_a(s, b);
            s->alu_a_n(s->ctx, Z80_ALU_AND, 15u);
            s->jr_local(s->ctx, Z80_CC_Z, done);
            s->def_local(s->ctx, lp);
            if (ins->op == MI_AVR_SHL) {
                s->add_hl_rr(s->ctx, Z80_RR_HL);
            } else {
                Z80CbOp hi_op = (ins->op == MI_AVR_SHR) ? Z80_CB_SRL : Z80_CB_SRA;
                s->cb_r(s->ctx, hi_op, Z80_R8_H);
                s->cb_r(s->ctx, Z80_CB_RR, Z80_R8_L);
            }
            s->dec_r(s->ctx, Z80_R8_A);
            s->jr_local(s->ctx, Z80_CC_NZ, lp);
            s->def_local(s->ctx, done);
            store_hl_to_r16(s, d, true);
            return true;
        }

        case MI_AVR_JMP: {
            uint32_t tb = ins->ops[0].u.block_id;
            if (blk_redir) tb = blk_redir[tb];
            s->br_blk(s->ctx, Z80_CC_AL, tb);
            return true;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            bool is_nz = (ins->op == MI_AVR_BR_NZ);
            uint32_t tb = ins->ops[1].u.block_id;
            if (blk_redir) tb = blk_redir[tb];
            if (invert_br) {
                is_nz = !is_nz;
                tb = inv_tgt_blk;
            }
            emit_br_zero(s, ins->ops[0].u.preg, w, is_nz, tb);
            return true;
        }

        case MI_AVR_BR_CMP: {
            MCond cc = ins->ops[2].u.cond;
            uint32_t tb = ins->ops[3].u.block_id;
            if (blk_redir) tb = blk_redir[tb];
            if (invert_br) {
                cc = z80_inv_cond(cc);
                tb = inv_tgt_blk;
            }
            if (ins->ops[1].kind == MOP_IMM) {
                emit_br_cmp_imm(s, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm, cc, w, tb);
            } else {
                emit_br_cmp_rr(s, ins->ops[0].u.preg, ins->ops[1].u.preg, cc, w, tb);
            }
            return true;
        }

        case MI_AVR_CMP_SET:
            emit_cmp_set(s, ins);
            return true;

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            if (tv == fv) {
                emit_mov_reg(s, d, tv, w);
                return true;
            }
            load_r8_lo_to_a(s, c);
            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
            if (d == tv) {
                uint32_t done = s->alloc_local(s->ctx);
                s->jr_local(s->ctx, Z80_CC_NZ, done);
                emit_mov_reg(s, d, fv, w);
                s->def_local(s->ctx, done);
            } else if (d == fv) {
                uint32_t done = s->alloc_local(s->ctx);
                s->jr_local(s->ctx, Z80_CC_Z, done);
                emit_mov_reg(s, d, tv, w);
                s->def_local(s->ctx, done);
            } else {
                uint32_t use_f = s->alloc_local(s->ctx);
                uint32_t done  = s->alloc_local(s->ctx);
                s->jr_local(s->ctx, Z80_CC_Z, use_f);
                emit_mov_reg(s, d, tv, w);
                s->jr_local(s->ctx, Z80_CC_AL, done);
                s->def_local(s->ctx, use_f);
                emit_mov_reg(s, d, fv, w);
                s->def_local(s->ctx, done);
            }
            return true;
        }

        case MI_AVR_CALL:
            s->call_sym(s->ctx, ins->ops[0].u.sym.name);
            return true;

        case MI_AVR_ICALL:
            load_r16_to_hl(s, ins->ops[0].u.preg);
            s->call_sym(s->ctx, "__z80_icall");
            return true;

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
            uint16_t nent = (uint16_t)jt->num_entries;

            load_r16_to_hl(s, idx);
            /* Unsigned range check: if idx >=u nent -> default_block */
            if (nent <= 255u) {
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
                s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
                s->br_blk(s->ctx, Z80_CC_NZ, def_b);
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
                s->alu_a_n(s->ctx, Z80_ALU_CP, (uint8_t)nent);
                s->br_blk(s->ctx, Z80_CC_NC, def_b);
            } else {
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_L);
                s->alu_a_n(s->ctx, Z80_ALU_SUB, (uint8_t)(nent & 0xFFu));
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_H);
                s->alu_a_n(s->ctx, Z80_ALU_SBC, (uint8_t)(nent >> 8u));
                s->br_blk(s->ctx, Z80_CC_NC, def_b);
            }
            /* HL = idx * 2 + jtable_base; HL = *(uint16_t *)HL; JP (HL) */
            s->add_hl_rr(s->ctx, Z80_RR_HL);
            s->push_rr(s->ctx, Z80_RR_DE);
            s->ld_rr_jtab(s->ctx, Z80_RR_DE, jtid);
            s->add_hl_rr(s->ctx, Z80_RR_DE);
            s->pop_rr(s->ctx, Z80_RR_DE);
            s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
            s->inc_rr(s->ctx, Z80_RR_HL);
            s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_MHL);
            s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
            s->jp_hl(s->ctx);
            return true;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg ptr = ins->ops[1].u.preg;
            emit_atomic_enter(s);
            load_r16_to_hl(s, ptr);
            if (w == 1u) {
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                store_a_to_r8_lo(s, d);
            } else if (d == Z80_R0) {
                s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_MHL);
                s->inc_rr(s->ctx, Z80_RR_HL);
                s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_MHL);
            } else if (d == Z80_R1) {
                s->ld_r_r(s->ctx, Z80_R8_C, Z80_R8_MHL);
                s->inc_rr(s->ctx, Z80_RR_HL);
                s->ld_r_r(s->ctx, Z80_R8_B, Z80_R8_MHL);
            } else {
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                s->ld_mem_a(s->ctx, z80_ram_addr(d));
                s->inc_rr(s->ctx, Z80_RR_HL);
                s->ld_r_r(s->ctx, Z80_R8_A, Z80_R8_MHL);
                s->ld_mem_a(s->ctx, (uint16_t)(z80_ram_addr(d) + 1u));
            }
            emit_atomic_leave(s);
            return true;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg val = ins->ops[0].u.preg;
            MPReg ptr = ins->ops[1].u.preg;
            emit_atomic_enter(s);
            load_r16_to_hl(s, ptr);
            if (w == 1u) {
                load_r8_lo_to_a(s, val);
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
            } else {
                load_r8_lo_to_a(s, val);
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                s->inc_rr(s->ctx, Z80_RR_HL);
                load_r8_hi_to_a(s, val);
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
            }
            emit_atomic_leave(s);
            return true;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d   = ins->ops[0].u.preg; /* early_clobber: disjoint from ptr & val */
            MPReg ptr = ins->ops[1].u.preg;
            MPReg val = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            emit_atomic_enter(s);
            /* Hold ptr in dedicated free index register IY throughout the RMW! */
            load_r16_to_hl(s, ptr);
            s->push_rr(s->ctx, Z80_RR_HL);
            s->pop_rr(s->ctx, Z80_RR_IY);

            /* Load old value into d (result register). */
            if (w == 1u) {
                s->ld_r_idx(s->ctx, true, Z80_R8_A, 0);
                store_a_to_r8_lo(s, d);
            } else {
                s->ld_r_idx(s->ctx, true, Z80_R8_L, 0);
                s->ld_r_idx(s->ctx, true, Z80_R8_H, 1);
                store_hl_to_r16(s, d, true);
            }

            /* Compute new value into A (w=1) or HL (w=2), then store to (IY+0..1). */
            if (w == 1u) {
                switch (rop) {
                    case PIR_RMW_XCHG:
                        load_r8_lo_to_a(s, val);
                        break;
                    case PIR_RMW_ADD:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_ADD, val);
                        break;
                    case PIR_RMW_SUB:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_SUB, val);
                        break;
                    case PIR_RMW_AND:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_AND, val);
                        break;
                    case PIR_RMW_NAND:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_AND, val);
                        s->misc_a(s->ctx, Z80_MISC_CPL);
                        break;
                    case PIR_RMW_OR:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_OR, val);
                        break;
                    case PIR_RMW_XOR:
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, Z80_ALU_XOR, val);
                        break;
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        uint32_t keep_old = s->alloc_local(s->ctx);
                        uint32_t done     = s->alloc_local(s->ctx);
                        bool is_signed = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                        bool is_min    = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                        load_r8_lo_to_a(s, d);
                        if (is_signed) {
                            alu8_a_with_r_lo(s, Z80_ALU_SUB, val);
                            emit_fix_signed_ovf(s);
                            s->jp_local(s->ctx, is_min ? Z80_CC_M : Z80_CC_P, keep_old);
                        } else {
                            alu8_a_with_r_lo(s, Z80_ALU_CP, val);
                            s->jr_local(s->ctx, is_min ? Z80_CC_C : Z80_CC_NC, keep_old);
                        }
                        load_r8_lo_to_a(s, val);
                        s->jr_local(s->ctx, Z80_CC_AL, done);
                        s->def_local(s->ctx, keep_old);
                        load_r8_lo_to_a(s, d);
                        s->def_local(s->ctx, done);
                        break;
                    }
                }
                s->ld_idx_r(s->ctx, true, 0, Z80_R8_A);
            } else {
                switch (rop) {
                    case PIR_RMW_XCHG:
                        load_r16_to_hl(s, val);
                        break;
                    case PIR_RMW_ADD:
                        if (val == Z80_R0 || val == Z80_R1) {
                            load_r16_to_hl(s, d);
                            s->add_hl_rr(s->ctx, (val == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                        } else {
                            load_r16_to_hl(s, d);
                            s->ld_a_mem(s->ctx, z80_ram_addr(val));
                            s->alu_a_r(s->ctx, Z80_ALU_ADD, Z80_R8_L);
                            s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
                            s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(val) + 1u));
                            s->alu_a_r(s->ctx, Z80_ALU_ADC, Z80_R8_H);
                            s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_A);
                        }
                        break;
                    case PIR_RMW_SUB:
                        if (val == Z80_R0 || val == Z80_R1) {
                            load_r16_to_hl(s, d);
                            s->alu_a_r(s->ctx, Z80_ALU_OR, Z80_R8_A);
                            s->sbc_hl_rr(s->ctx, (val == Z80_R0) ? Z80_RR_DE : Z80_RR_BC);
                        } else {
                            s->ld_rr_nn(s->ctx, Z80_RR_HL, z80_ram_addr(val));
                            load_r8_lo_to_a(s, d);
                            s->alu_a_r(s->ctx, Z80_ALU_SUB, Z80_R8_MHL);
                            s->ld_mem_a(s->ctx, Z80_RT_TMP_ADDR);
                            s->inc_rr(s->ctx, Z80_RR_HL);
                            load_r8_hi_to_a(s, d);
                            s->alu_a_r(s->ctx, Z80_ALU_SBC, Z80_R8_MHL);
                            s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_A);
                            s->ld_a_mem(s->ctx, Z80_RT_TMP_ADDR);
                            s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
                        }
                        break;
                    case PIR_RMW_AND:
                    case PIR_RMW_NAND:
                    case PIR_RMW_OR:
                    case PIR_RMW_XOR: {
                        Z80AluOp aop = (rop == PIR_RMW_OR)  ? Z80_ALU_OR
                                     : (rop == PIR_RMW_XOR) ? Z80_ALU_XOR : Z80_ALU_AND;
                        load_r8_lo_to_a(s, d);
                        alu8_a_with_r_lo(s, aop, val);
                        if (rop == PIR_RMW_NAND) s->misc_a(s->ctx, Z80_MISC_CPL);
                        s->ld_mem_a(s->ctx, Z80_RT_TMP_ADDR);
                        load_r8_hi_to_a(s, d);
                        if (val == Z80_R0)      s->alu_a_r(s->ctx, aop, Z80_R8_D);
                        else if (val == Z80_R1) s->alu_a_r(s->ctx, aop, Z80_R8_B);
                        else {
                            s->ld_rr_nn(s->ctx, Z80_RR_HL, (uint16_t)(z80_ram_addr(val) + 1u));
                            s->alu_a_r(s->ctx, aop, Z80_R8_MHL);
                        }
                        if (rop == PIR_RMW_NAND) s->misc_a(s->ctx, Z80_MISC_CPL);
                        s->ld_r_r(s->ctx, Z80_R8_H, Z80_R8_A);
                        s->ld_a_mem(s->ctx, Z80_RT_TMP_ADDR);
                        s->ld_r_r(s->ctx, Z80_R8_L, Z80_R8_A);
                        break;
                    }
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        uint32_t keep_old = s->alloc_local(s->ctx);
                        uint32_t done     = s->alloc_local(s->ctx);
                        bool is_signed = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                        bool is_min    = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                        emit_sub16_flags_rr(s, d, val);
                        if (is_signed) {
                            emit_fix_signed_ovf(s);
                            s->jp_local(s->ctx, is_min ? Z80_CC_M : Z80_CC_P, keep_old);
                        } else {
                            s->jr_local(s->ctx, is_min ? Z80_CC_C : Z80_CC_NC, keep_old);
                        }
                        load_r16_to_hl(s, val);
                        s->jr_local(s->ctx, Z80_CC_AL, done);
                        s->def_local(s->ctx, keep_old);
                        load_r16_to_hl(s, d);
                        s->def_local(s->ctx, done);
                        break;
                    }
                }
                s->ld_idx_r(s->ctx, true, 0, Z80_R8_L);
                s->ld_idx_r(s->ctx, true, 1, Z80_R8_H);
            }
            emit_atomic_leave(s);
            return true;
        }

        case MI_AVR_ATOMIC_CAS: {
            /* Pinned by z80_isel.c: d_old=R0(DE), d_ok=R1(BC), ptr=R2, exp=R3, des=R4. */
            uint32_t fail = s->alloc_local(s->ctx);
            uint32_t done = s->alloc_local(s->ctx);
            emit_atomic_enter(s);
            s->ld_rr_mem(s->ctx, Z80_RR_HL, z80_ram_addr(Z80_R2)); /* HL = ptr */
            if (w == 1u) {
                s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_MHL);
                s->ld_r_n(s->ctx, Z80_R8_D, 0u);
                s->ld_a_mem(s->ctx, z80_ram_addr(Z80_R3));
                s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_E);
                s->jr_local(s->ctx, Z80_CC_NZ, fail);
                s->ld_a_mem(s->ctx, z80_ram_addr(Z80_R4));
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
            } else {
                s->ld_r_r(s->ctx, Z80_R8_E, Z80_R8_MHL);
                s->inc_rr(s->ctx, Z80_RR_HL);
                s->ld_r_r(s->ctx, Z80_R8_D, Z80_R8_MHL);
                s->dec_rr(s->ctx, Z80_RR_HL);
                s->ld_a_mem(s->ctx, z80_ram_addr(Z80_R3));
                s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_E);
                s->jr_local(s->ctx, Z80_CC_NZ, fail);
                s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(Z80_R3) + 1u));
                s->alu_a_r(s->ctx, Z80_ALU_CP, Z80_R8_D);
                s->jr_local(s->ctx, Z80_CC_NZ, fail);
                s->ld_a_mem(s->ctx, z80_ram_addr(Z80_R4));
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
                s->inc_rr(s->ctx, Z80_RR_HL);
                s->ld_a_mem(s->ctx, (uint16_t)(z80_ram_addr(Z80_R4) + 1u));
                s->ld_r_r(s->ctx, Z80_R8_MHL, Z80_R8_A);
            }
            s->ld_rr_nn(s->ctx, Z80_RR_BC, 1u);
            s->jr_local(s->ctx, Z80_CC_AL, done);
            s->def_local(s->ctx, fail);
            s->ld_rr_nn(s->ctx, Z80_RR_BC, 0u);
            s->def_local(s->ctx, done);
            emit_atomic_leave(s);
            return true;
        }

        case MI_AVR_RET:
            s->ret(s->ctx);
            return true;

        case MI_AVR_TRAP:
            /* Exit with code 132 (PIR_INTERP_TRAP) on ucsim_z80 / halt on real HW. */
            s->ld_r_n(s->ctx, Z80_R8_A, 132u);
            s->ld_mem_a(s->ctx, 0xFFFEu);
            s->ld_r_n(s->ctx, Z80_R8_A, 0x73u);
            s->ld_mem_a(s->ctx, 0xFFFFu);
            s->halt(s->ctx);
            return true;

        default:
            return false;
    }
}

/* =========================================================================
 * Text Assembly Emitter (Zilog Z80 / GAS-compatible syntax)
 * ========================================================================= */

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    const uint32_t *blk_off;
    uint32_t        cur_fn_idx;
    uint32_t        cur_blk;
    uint32_t        local_seq;
} Z80AsmCtx;

static bool z80_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "a", "b", "c", "d", "e", "f", "h", "l", "i", "r",
        "af", "bc", "de", "hl", "ix", "iy", "sp",
        "nz", "z", "nc", "po", "pe", "p", "m"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static const char *r8_name(Z80Reg8 r) {
    static const char *const N[8] = { "B", "C", "D", "E", "H", "L", "(HL)", "A" };
    return N[(unsigned)r & 7u];
}

static const char *rr_name(Z80Reg16 rr) {
    static const char *const N[7] = { "BC", "DE", "HL", "SP", "AF", "IX", "IY" };
    return N[(unsigned)rr % 7u];
}

static const char *cc_name(Z80Cond cc) {
    static const char *const N[9] = { "NZ", "Z", "NC", "C", "PO", "PE", "P", "M", "" };
    return N[(unsigned)cc % 9u];
}

static void asm_ld_r_r(void *v, Z80Reg8 d, Z80Reg8 s) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, %s\n", r8_name(d), r8_name(s));
}
static void asm_ld_r_n(void *v, Z80Reg8 d, uint8_t n) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, 0x%02X\n", r8_name(d), (unsigned)n);
}
static void asm_ld_a_mem(void *v, uint16_t addr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD A, (0x%04X)\n", (unsigned)addr);
}
static void asm_ld_mem_a(void *v, uint16_t addr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD (0x%04X), A\n", (unsigned)addr);
}
static void asm_ld_a_ind_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD A, (%s)\n", rr_name(rr));
}
static void asm_ld_ind_rr_a(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD (%s), A\n", rr_name(rr));
}
static void asm_ld_r_idx(void *v, bool is_iy, Z80Reg8 d, int8_t disp) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    const char *ir = is_iy ? "IY" : "IX";
    if (disp >= 0) fprintf(c->base.out, "\tLD %s, (%s+%d)\n", r8_name(d), ir, (int)disp);
    else           fprintf(c->base.out, "\tLD %s, (%s%d)\n", r8_name(d), ir, (int)disp);
}
static void asm_ld_idx_r(void *v, bool is_iy, int8_t disp, Z80Reg8 src) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    const char *ir = is_iy ? "IY" : "IX";
    if (disp >= 0) fprintf(c->base.out, "\tLD (%s+%d), %s\n", ir, (int)disp, r8_name(src));
    else           fprintf(c->base.out, "\tLD (%s%d), %s\n", ir, (int)disp, r8_name(src));
}
static void asm_alu_a_r(void *v, Z80AluOp op, Z80Reg8 r) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    static const char *const OPS[8] = { "ADD A,", "ADC A,", "SUB", "SBC A,", "AND", "XOR", "OR", "CP" };
    fprintf(c->base.out, "\t%s %s\n", OPS[(unsigned)op & 7u], r8_name(r));
}
static void asm_alu_a_n(void *v, Z80AluOp op, uint8_t n) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    static const char *const OPS[8] = { "ADD A,", "ADC A,", "SUB", "SBC A,", "AND", "XOR", "OR", "CP" };
    fprintf(c->base.out, "\t%s 0x%02X\n", OPS[(unsigned)op & 7u], (unsigned)n);
}
static void asm_inc_r(void *v, Z80Reg8 r) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tINC %s\n", r8_name(r));
}
static void asm_dec_r(void *v, Z80Reg8 r) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tDEC %s\n", r8_name(r));
}
static void asm_misc_a(void *v, Z80MiscOp op) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    const char *mn = "NOP";
    switch (op) {
        case Z80_MISC_RLCA: mn = "RLCA"; break;
        case Z80_MISC_RRCA: mn = "RRCA"; break;
        case Z80_MISC_RLA:  mn = "RLA";  break;
        case Z80_MISC_RRA:  mn = "RRA";  break;
        case Z80_MISC_CPL:  mn = "CPL";  break;
        case Z80_MISC_SCF:  mn = "SCF";  break;
        case Z80_MISC_CCF:  mn = "CCF";  break;
    }
    fprintf(c->base.out, "\t%s\n", mn);
}
static void asm_cb_r(void *v, Z80CbOp op, Z80Reg8 r) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    const char *mn = "SRL";
    switch (op) {
        case Z80_CB_RLC: mn = "RLC"; break;
        case Z80_CB_RRC: mn = "RRC"; break;
        case Z80_CB_RL:  mn = "RL";  break;
        case Z80_CB_RR:  mn = "RR";  break;
        case Z80_CB_SLA: mn = "SLA"; break;
        case Z80_CB_SRA: mn = "SRA"; break;
        case Z80_CB_SRL: mn = "SRL"; break;
    }
    fprintf(c->base.out, "\t%s %s\n", mn, r8_name(r));
}
static void asm_bit_r(void *v, uint8_t bit, Z80Reg8 r) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tBIT %u, %s\n", (unsigned)bit, r8_name(r));
}
static void asm_ld_rr_nn(void *v, Z80Reg16 rr, uint16_t nn) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, 0x%04X\n", rr_name(rr), (unsigned)nn);
}
static void asm_ld_rr_sym(void *v, Z80Reg16 rr, const char *sym, int64_t off) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, ", rr_name(rr));
    pir_asm_emit_sym(c->base.out, c->base.target, sym, NULL, z80_needs_sym_quote);
    if (off > 0)      fprintf(c->base.out, "+%" PRId64, off);
    else if (off < 0) fprintf(c->base.out, "%" PRId64, off);
    fputc('\n', c->base.out);
}
static void asm_ld_rr_jtab(void *v, Z80Reg16 rr, uint32_t jtid) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, .Ljtab_%u_%u\n", rr_name(rr), c->cur_fn_idx, jtid);
}
static void asm_ld_rr_mem(void *v, Z80Reg16 rr, uint16_t addr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD %s, (0x%04X)\n", rr_name(rr), (unsigned)addr);
}
static void asm_ld_mem_rr(void *v, uint16_t addr, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tLD (0x%04X), %s\n", (unsigned)addr, rr_name(rr));
}
static void asm_add_hl_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tADD HL, %s\n", rr_name(rr));
}
static void asm_sbc_hl_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tSBC HL, %s\n", rr_name(rr));
}
static void asm_add_ix_sp(void *v) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fputs("\tADD IX, SP\n", c->base.out);
}
static void asm_inc_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tINC %s\n", rr_name(rr));
}
static void asm_dec_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tDEC %s\n", rr_name(rr));
}
static void asm_push_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tPUSH %s\n", rr_name(rr));
}
static void asm_pop_rr(void *v, Z80Reg16 rr) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, "\tPOP %s\n", rr_name(rr));
}
static void asm_ex_de_hl(void *v) { fputs("\tEX DE, HL\n", ((Z80AsmCtx *)v)->base.out); }
static void asm_ld_sp_hl(void *v) { fputs("\tLD SP, HL\n", ((Z80AsmCtx *)v)->base.out); }
static void asm_ld_sp_ix(void *v) { fputs("\tLD SP, IX\n", ((Z80AsmCtx *)v)->base.out); }

static bool asm_can_jr(const Z80AsmCtx *c, Z80Cond cc, uint32_t target_b) {
    if (cc != Z80_CC_AL && cc != Z80_CC_NZ && cc != Z80_CC_Z &&
        cc != Z80_CC_NC && cc != Z80_CC_C) {
        return false;
    }
    if (!c->blk_off) return false;
    int64_t from = (int64_t)c->blk_off[c->cur_blk + 1u];
    int64_t to   = (int64_t)c->blk_off[target_b];
    int64_t diff = to - from;
    return diff >= -100 && diff <= 100;
}

static void asm_br_blk(void *v, Z80Cond cc, uint32_t target_b) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    bool use_jr = asm_can_jr(c, cc, target_b);
    const char *mn = use_jr ? "JR" : "JP";
    if (cc == Z80_CC_AL) {
        fprintf(c->base.out, "\t%s .Lbb_%u_%u\n", mn, c->cur_fn_idx, target_b);
    } else {
        fprintf(c->base.out, "\t%s %s, .Lbb_%u_%u\n", mn, cc_name(cc), c->cur_fn_idx, target_b);
    }
}
static void asm_call_sym(void *v, const char *sym) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fputs("\tCALL ", c->base.out);
    pir_asm_emit_sym(c->base.out, c->base.target, sym, NULL, z80_needs_sym_quote);
    fputc('\n', c->base.out);
}
static void asm_jp_hl(void *v)  { fputs("\tJP (HL)\n", ((Z80AsmCtx *)v)->base.out); }
static void asm_ret(void *v)    { fputs("\tRET\n",     ((Z80AsmCtx *)v)->base.out); }
static void asm_halt(void *v)   { fputs("\tHALT\n",    ((Z80AsmCtx *)v)->base.out); }
static void asm_di(void *v)     { fputs("\tDI\n",      ((Z80AsmCtx *)v)->base.out); }
static void asm_ei(void *v)     { fputs("\tEI\n",      ((Z80AsmCtx *)v)->base.out); }
static void asm_ld_a_i(void *v) { fputs("\tLD A, I\n", ((Z80AsmCtx *)v)->base.out); }

static uint32_t asm_alloc_local(void *v) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    return ++c->local_seq;
}
static void asm_def_local(void *v, uint32_t lid) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    fprintf(c->base.out, ".Lz%u_%u:\n", c->cur_fn_idx, lid);
}
static void asm_jr_local(void *v, Z80Cond cc, uint32_t lid) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    if (cc == Z80_CC_AL) fprintf(c->base.out, "\tJR .Lz%u_%u\n", c->cur_fn_idx, lid);
    else                 fprintf(c->base.out, "\tJR %s, .Lz%u_%u\n", cc_name(cc), c->cur_fn_idx, lid);
}
static void asm_jp_local(void *v, Z80Cond cc, uint32_t lid) {
    Z80AsmCtx *c = (Z80AsmCtx *)v;
    if (cc == Z80_CC_AL) fprintf(c->base.out, "\tJP .Lz%u_%u\n", c->cur_fn_idx, lid);
    else                 fprintf(c->base.out, "\tJP %s, .Lz%u_%u\n", cc_name(cc), c->cur_fn_idx, lid);
}

static Z80LowSink make_asm_sink(Z80AsmCtx *ctx) {
    Z80LowSink s;
    memset(&s, 0, sizeof(s));
    s.ctx         = ctx;
    s.ld_r_r      = asm_ld_r_r;
    s.ld_r_n      = asm_ld_r_n;
    s.ld_a_mem    = asm_ld_a_mem;
    s.ld_mem_a    = asm_ld_mem_a;
    s.ld_a_ind_rr = asm_ld_a_ind_rr;
    s.ld_ind_rr_a = asm_ld_ind_rr_a;
    s.ld_r_idx    = asm_ld_r_idx;
    s.ld_idx_r    = asm_ld_idx_r;
    s.alu_a_r     = asm_alu_a_r;
    s.alu_a_n     = asm_alu_a_n;
    s.inc_r       = asm_inc_r;
    s.dec_r       = asm_dec_r;
    s.misc_a      = asm_misc_a;
    s.cb_r        = asm_cb_r;
    s.bit_r       = asm_bit_r;
    s.ld_rr_nn    = asm_ld_rr_nn;
    s.ld_rr_sym   = asm_ld_rr_sym;
    s.ld_rr_jtab  = asm_ld_rr_jtab;
    s.ld_rr_mem   = asm_ld_rr_mem;
    s.ld_mem_rr   = asm_ld_mem_rr;
    s.add_hl_rr   = asm_add_hl_rr;
    s.sbc_hl_rr   = asm_sbc_hl_rr;
    s.add_ix_sp   = asm_add_ix_sp;
    s.inc_rr      = asm_inc_rr;
    s.dec_rr      = asm_dec_rr;
    s.push_rr     = asm_push_rr;
    s.pop_rr      = asm_pop_rr;
    s.ex_de_hl    = asm_ex_de_hl;
    s.ld_sp_hl    = asm_ld_sp_hl;
    s.ld_sp_ix    = asm_ld_sp_ix;
    s.br_blk      = asm_br_blk;
    s.call_sym    = asm_call_sym;
    s.jp_hl       = asm_jp_hl;
    s.ret         = asm_ret;
    s.halt        = asm_halt;
    s.di          = asm_di;
    s.ei          = asm_ei;
    s.ld_a_i      = asm_ld_a_i;
    s.alloc_local = asm_alloc_local;
    s.def_local   = asm_def_local;
    s.jr_local    = asm_jr_local;
    s.jp_local    = asm_jp_local;
    return s;
}

static bool z80_asm_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Z80AsmCtx *ctx = (Z80AsmCtx *)em->ctx;
    (void)mod;
    fprintf(ctx->base.out, "\t; Generated by pirc for %s (Zilog Z80)\n", target->triple);
    return true;
}

static bool z80_asm_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Z80AsmCtx *ctx = (Z80AsmCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb = mf->blocks.len;

    ctx->cur_fn_idx = mf->fn_index;
    ctx->local_seq  = 0u;

    if (fn->section && fn->section[0] != '\0') {
        fprintf(ctx->base.out, "\t.section %s, \"ax\", @progbits\n", fn->section);
    } else {
        fputs("\t.text\n", ctx->base.out);
    }
    if (fn->linkage == PIR_LINK_EXPORT) {
        fputs("\t.globl ", ctx->base.out);
        pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
        fputc('\n', ctx->base.out);
    } else if (fn->linkage == PIR_LINK_WEAK) {
        fputs("\t.weak ", ctx->base.out);
        pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
        fputc('\n', ctx->base.out);
    }
    fputs("\t.type ", ctx->base.out);
    pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
    fputs(", @function\n", ctx->base.out);
    pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
    fputs(":\n", ctx->base.out);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_off) abort();
    uint32_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur_off;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur_off += z80_est_inst_bytes(&blk->insts.data[j]);
        }
    }
    blk_off[nb]  = cur_off;
    ctx->blk_off = blk_off;

    Z80LowSink sink = make_asm_sink(ctx);
    bool ok = true;

    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        if (b > 0u) {
            fprintf(ctx->base.out, ".Lbb_%u_%u:\n", mf->fn_index, b);
        }
        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip && blk_skip[next_b]) next_b++;

        const MBlock *blk = &mf->blocks.data[b];
        Z80TailPlan tp = z80_plan_block_tail(blk, blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            if (tp.skip_last_jmp && j == tp.last_idx) continue;
            bool inv = (tp.invert_br && j == tp.prev_idx);
            if (!pir_z80_emit_mir_inst(&sink, mf, blk_redir, &blk->insts.data[j],
                                       inv, tp.inv_tgt_blk)) {
                ok = false;
            }
        }
    }

    fputs("\t.size ", ctx->base.out);
    pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
    fputs(", .-", ctx->base.out);
    pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
    fputc('\n', ctx->base.out);

    /* Emit .rodata jump tables for switch statements in this function */
    if (mf->jtables.len > 0u) {
        fputs("\t.section .rodata\n", ctx->base.out);
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            const MJTable *t = &mf->jtables.data[jt];
            fprintf(ctx->base.out, ".Ljtab_%u_%u:\n", mf->fn_index, jt);
            for (uint32_t e = 0u; e < t->num_entries; ++e) {
                uint32_t tb = blk_redir ? blk_redir[t->targets[e]] : t->targets[e];
                if (tb == 0u) {
                    fputs("\t.short ", ctx->base.out);
                    pir_asm_emit_sym(ctx->base.out, ctx->base.target, fn->name, NULL, z80_needs_sym_quote);
                    fputc('\n', ctx->base.out);
                } else {
                    fprintf(ctx->base.out, "\t.short .Lbb_%u_%u\n", mf->fn_index, tb);
                }
            }
        }
        fputs("\t.text\n", ctx->base.out);
    }

    ctx->blk_redir = NULL;
    ctx->blk_off   = NULL;
    free(blk_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

void pir_z80_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Z80AsmCtx *ctx = (Z80AsmCtx *)calloc(1u, sizeof(Z80AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, z80_needs_sym_quote,
                              z80_asm_emit_function);
    ctx->base.header_prefix = "; ";
    em->emit_module_header  = z80_asm_emit_header;
}

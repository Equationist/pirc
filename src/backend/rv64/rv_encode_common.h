/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared RISC-V (RV32 / RV64) ELF relocation constants, instruction-word
 * encoders, and common helper routines.
 */

#ifndef PIR_BACKEND_RV_ENCODE_COMMON_H
#define PIR_BACKEND_RV_ENCODE_COMMON_H

#include "backend/mir.h"
#include "obj/obj.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Standard RISC-V ELF relocation types */
#define R_RISCV_CALL_PLT     19u
#define R_RISCV_GOT_HI20     20u
#define R_RISCV_PCREL_HI20   23u
#define R_RISCV_PCREL_LO12_I 24u
#define R_RISCV_TPREL_HI20   29u
#define R_RISCV_TPREL_LO12_I 30u
#define R_RISCV_TPREL_ADD    32u

static inline uint32_t rv_rnum(MPReg r) { return rv32_reg_num(r) & 31u; }

/* ---- Core 32-bit RISC-V instruction-word encoders ---- */

static inline uint32_t rv_r(uint32_t f7, uint32_t rs2, uint32_t rs1,
                            uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25u) | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | op;
}

static inline uint32_t rv_i(int32_t imm12, uint32_t rs1, uint32_t f3,
                            uint32_t rd, uint32_t op) {
    return (((uint32_t)imm12 & 0xFFFu) << 20u) | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | op;
}

static inline uint32_t rv_s(int32_t imm12, uint32_t rs2, uint32_t rs1,
                            uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm12 & 0xFFFu;
    return ((u >> 5u) << 25u) | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u) |
           ((u & 0x1Fu) << 7u) | op;
}

static inline uint32_t rv_b(int32_t imm13, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)imm13;
    return (((u >> 12u) & 1u) << 31u)
         | (((u >> 5u) & 0x3Fu) << 25u)
         | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u)
         | (((u >> 1u) & 0xFu) << 8u)
         | (((u >> 11u) & 1u) << 7u)
         | 0x63u;
}

static inline uint32_t rv_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return (imm20 << 12u) | (rd << 7u) | op;
}

static inline uint32_t rv_j(int32_t imm21, uint32_t rd) {
    uint32_t u = (uint32_t)imm21;
    return (((u >> 20u) & 1u) << 31u)
         | (((u >> 1u) & 0x3FFu) << 21u)
         | (((u >> 11u) & 1u) << 20u)
         | (((u >> 12u) & 0xFFu) << 12u)
         | (rd << 7u) | 0x6Fu;
}

static inline uint32_t rv_amo(uint32_t f5, uint32_t aq, uint32_t rl, uint32_t rs2,
                              uint32_t rs1, uint32_t f3, uint32_t rd) {
    return (f5 << 27u) | (aq << 26u) | (rl << 25u) | (rs2 << 20u)
         | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | 0x2Fu;
}

static inline uint32_t rv_r4(uint32_t rs3, uint32_t fmt, uint32_t rs2, uint32_t rs1,
                             uint32_t rm, uint32_t rd, uint32_t op) {
    return (rs3 << 27u) | (fmt << 25u) | (rs2 << 20u) | (rs1 << 15u)
         | (rm << 12u) | (rd << 7u) | op;
}

/* ---- Shared FP / Branch / Fence / ELF Helpers ---- */

static inline uint32_t rv_fp_fmv(uint8_t width, uint32_t fd, uint32_t fs) {
    return rv_r(0x10u | ((width == 4u) ? 0u : 1u), fs, fs, 0u, fd, 0x53u);
}

static inline uint32_t rv_fp_arith(MOpcode op, uint8_t width,
                                   uint32_t fd, uint32_t fs1, uint32_t fs2) {
    uint32_t fmt = (width == 4u) ? 0u : 1u;
    uint32_t f7  = (op == MI_RV32_FADD) ? 0x00u
                 : (op == MI_RV32_FSUB) ? 0x04u
                 : (op == MI_RV32_FMUL) ? 0x08u : 0x0Cu;
    return rv_r(f7 | fmt, fs2, fs1, 7u, fd, 0x53u);
}

static inline uint32_t rv_fp_unary(MOpcode op, uint8_t width, uint32_t fd, uint32_t fs) {
    uint32_t fmt = (width == 4u) ? 0u : 1u;
    if (op == MI_RV32_FSQRT) return rv_r(0x2Cu | fmt, 0u, fs, 7u, fd, 0x53u);
    return rv_r(0x10u | fmt, fs, fs, (op == MI_RV32_FNEG) ? 1u : 2u, fd, 0x53u);
}

static inline uint32_t rv_fp_cmp(MOpcode op, uint8_t width,
                                 uint32_t rd, uint32_t fs1, uint32_t fs2) {
    uint32_t fmt = (width == 4u) ? 0u : 1u;
    uint32_t f3  = (op == MI_RV32_FEQ) ? 2u : (op == MI_RV32_FLT) ? 1u : 0u;
    return rv_r(0x50u | fmt, fs2, fs1, f3, rd, 0x53u);
}

static inline uint32_t rv_fence_word(PirMemOrder ord) {
    switch (ord) {
        case PIR_ORDER_ACQUIRE: return 0x0230000Fu;
        case PIR_ORDER_RELEASE: return 0x0310000Fu;
        case PIR_ORDER_NONE:
        case PIR_ORDER_RELAXED: return 0u;
        case PIR_ORDER_ACQ_REL:
        case PIR_ORDER_SEQ_CST: return 0x0330000Fu;
    }
    return 0u;
}

static inline void rv_bcc_info(MCond c, uint32_t *out_f3, bool *out_swap) {
    *out_swap = false;
    switch ((unsigned)c) {
        case MCOND_EQ: *out_f3 = 0u; break;
        case MCOND_NE: *out_f3 = 1u; break;
        case MCOND_LT: *out_f3 = 4u; break;
        case MCOND_GE: *out_f3 = 5u; break;
        case MCOND_GT: *out_f3 = 4u; *out_swap = true; break;
        case MCOND_LE: *out_f3 = 5u; *out_swap = true; break;
        case MCOND_CC: *out_f3 = 6u; break;
        case MCOND_CS: *out_f3 = 7u; break;
        case MCOND_HI: *out_f3 = 6u; *out_swap = true; break;
        case MCOND_LS: *out_f3 = 7u; *out_swap = true; break;
        default:       *out_f3 = 0u; break;
    }
}

static inline PirObjSymBind rv_obj_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static inline uint32_t rv_make_pcrel_anchor(PirObj *obj, uint32_t cur_sec,
                                            uint32_t cur_fn_idx, uint32_t *local_seq,
                                            uint64_t pos) {
    char lbl[64];
    snprintf(lbl, sizeof(lbl), ".Lpcrel_%u_%u", cur_fn_idx, (*local_seq)++);
    return pir_obj_define_sym(obj, lbl, true, cur_sec, pos, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
}

static inline void rv_patch_b12(PirObj *obj, uint32_t sec_idx, uint64_t pos, int32_t delta) {
    const uint8_t *p = obj->secs[sec_idx].data + pos;
    uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                  | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
    uint32_t rs2 = (orig >> 20u) & 31u;
    uint32_t rs1 = (orig >> 15u) & 31u;
    uint32_t f3  = (orig >> 12u) & 7u;
    pir_obj_patch_u32_le(obj, sec_idx, pos, rv_b(delta, rs2, rs1, f3));
}

#endif /* PIR_BACKEND_RV_ENCODE_COMMON_H */

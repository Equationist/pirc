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

static inline const char *rv_gp_name(MPReg r) {
    static const char *const N[32] = {
        "zero", "ra", "sp",  "gp",  "tp", "t0", "t1", "t2",
        "s0",   "s1", "a0",  "a1",  "a2", "a3", "a4", "a5",
        "a6",   "a7", "s2",  "s3",  "s4", "s5", "s6", "s7",
        "s8",   "s9", "s10", "s11", "t3", "t4", "t5", "t6"
    };
    return N[rv32_reg_num(r) & 31u];
}

static inline const char *rv_fp_name(MPReg r) {
    static const char *const N[32] = {
        "ft0", "ft1", "ft2",  "ft3",  "ft4", "ft5", "ft6",  "ft7",
        "fs0", "fs1", "fa0",  "fa1",  "fa2", "fa3", "fa4",  "fa5",
        "fa6", "fa7", "fs2",  "fs3",  "fs4", "fs5", "fs6",  "fs7",
        "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"
    };
    return N[rv32_reg_num(r) & 31u];
}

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

/* ---- Shared Scalar ALU / Load-Store / FP / Fence / RMW Tables ---- */

typedef struct {
    const char *mn64;     /* RV32 / RV64 64-bit mnemonic */
    const char *mn32w;    /* RV64 32-bit W-suffix mnemonic (NULL if none) */
    uint8_t     f7;       /* R-type funct7, or 0x20 for SRAI imm[10] */
    uint8_t     f3;       /* funct3 */
    uint8_t     op64;     /* opcode (0x33 or 0x13) */
    uint8_t     op32w;    /* RV64 W-suffix opcode (0x3B or 0x1B), or 0 */
    bool        is_imm;   /* true for I-type */
    bool        is_shift; /* true for SLLI/SRLI/SRAI */
} RvAluDesc;

static inline const RvAluDesc *rv_alu_desc(MOpcode op) {
    static const RvAluDesc T[MI_RV32_SLTIU - MI_RV32_ADD + 1u] = {
        [MI_RV32_ADD   - MI_RV32_ADD] = { "add",   "addw",  0x00u, 0u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_ADDI  - MI_RV32_ADD] = { "addi",  "addiw", 0x00u, 0u, 0x13u, 0x1Bu, true,  false },
        [MI_RV32_SUB   - MI_RV32_ADD] = { "sub",   "subw",  0x20u, 0u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_MUL   - MI_RV32_ADD] = { "mul",   "mulw",  0x01u, 0u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_MULH  - MI_RV32_ADD] = { "mulh",  NULL,    0x01u, 1u, 0x33u, 0x00u, false, false },
        [MI_RV32_MULHU - MI_RV32_ADD] = { "mulhu", NULL,    0x01u, 3u, 0x33u, 0x00u, false, false },
        [MI_RV32_DIV   - MI_RV32_ADD] = { "div",   "divw",  0x01u, 4u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_DIVU  - MI_RV32_ADD] = { "divu",  "divuw", 0x01u, 5u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_REM   - MI_RV32_ADD] = { "rem",   "remw",  0x01u, 6u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_REMU  - MI_RV32_ADD] = { "remu",  "remuw", 0x01u, 7u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_AND   - MI_RV32_ADD] = { "and",   NULL,    0x00u, 7u, 0x33u, 0x00u, false, false },
        [MI_RV32_ANDI  - MI_RV32_ADD] = { "andi",  NULL,    0x00u, 7u, 0x13u, 0x00u, true,  false },
        [MI_RV32_OR    - MI_RV32_ADD] = { "or",    NULL,    0x00u, 6u, 0x33u, 0x00u, false, false },
        [MI_RV32_ORI   - MI_RV32_ADD] = { "ori",   NULL,    0x00u, 6u, 0x13u, 0x00u, true,  false },
        [MI_RV32_XOR   - MI_RV32_ADD] = { "xor",   NULL,    0x00u, 4u, 0x33u, 0x00u, false, false },
        [MI_RV32_XORI  - MI_RV32_ADD] = { "xori",  NULL,    0x00u, 4u, 0x13u, 0x00u, true,  false },
        [MI_RV32_SLL   - MI_RV32_ADD] = { "sll",   "sllw",  0x00u, 1u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_SLLI  - MI_RV32_ADD] = { "slli",  "slliw", 0x00u, 1u, 0x13u, 0x1Bu, true,  true  },
        [MI_RV32_SRL   - MI_RV32_ADD] = { "srl",   "srlw",  0x00u, 5u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_SRLI  - MI_RV32_ADD] = { "srli",  "srliw", 0x00u, 5u, 0x13u, 0x1Bu, true,  true  },
        [MI_RV32_SRA   - MI_RV32_ADD] = { "sra",   "sraw",  0x20u, 5u, 0x33u, 0x3Bu, false, false },
        [MI_RV32_SRAI  - MI_RV32_ADD] = { "srai",  "sraiw", 0x20u, 5u, 0x13u, 0x1Bu, true,  true  },
        [MI_RV32_SLT   - MI_RV32_ADD] = { "slt",   NULL,    0x00u, 2u, 0x33u, 0x00u, false, false },
        [MI_RV32_SLTI  - MI_RV32_ADD] = { "slti",  NULL,    0x00u, 2u, 0x13u, 0x00u, true,  false },
        [MI_RV32_SLTU  - MI_RV32_ADD] = { "sltu",  NULL,    0x00u, 3u, 0x33u, 0x00u, false, false },
        [MI_RV32_SLTIU - MI_RV32_ADD] = { "sltiu", NULL,    0x00u, 3u, 0x13u, 0x00u, true,  false },
    };
    if (op < MI_RV32_ADD || op > MI_RV32_SLTIU) return NULL;
    return &T[op - MI_RV32_ADD];
}

static inline uint32_t rv_enc_alu_word(const RvAluDesc *d, bool is_rv64, uint8_t width,
                                       uint32_t rd, uint32_t rs1, uint32_t rs2_or_imm) {
    uint32_t opc = (is_rv64 && width == 4u && d->op32w != 0u) ? (uint32_t)d->op32w : (uint32_t)d->op64;
    if (!d->is_imm) {
        return rv_r(d->f7, rs2_or_imm, rs1, d->f3, rd, opc);
    }
    int32_t imm12;
    if (d->is_shift) {
        uint32_t sh = rs2_or_imm & ((is_rv64 && width != 4u) ? 63u : 31u);
        imm12 = (int32_t)(((d->f7 & 0x20u) ? 0x400u : 0u) | sh);
    } else {
        imm12 = (int32_t)rs2_or_imm;
    }
    return rv_i(imm12, rs1, d->f3, rd, opc);
}

static inline const char *rv_ld_mnem(uint8_t width, bool is_signed, bool is_rv64) {
    static const char *const S[4] = { "lb",  "lh",  "lw",  "ld" };
    static const char *const U[4] = { "lbu", "lhu", "lwu", "ld" };
    uint32_t idx = (width == 1u) ? 0u : (width == 2u) ? 1u : (width == 4u) ? 2u : 3u;
    return (is_signed || (!is_rv64 && idx == 2u)) ? S[idx] : U[idx];
}

static inline uint32_t rv_ld_f3(uint8_t width, bool is_signed, bool is_rv64) {
    static const uint8_t S[4] = { 0u, 1u, 2u, 3u };
    static const uint8_t U[4] = { 4u, 5u, 6u, 3u };
    uint32_t idx = (width == 1u) ? 0u : (width == 2u) ? 1u : (width == 4u) ? 2u : 3u;
    return (is_signed || (!is_rv64 && idx == 2u)) ? (uint32_t)S[idx] : (uint32_t)U[idx];
}

static inline const char *rv_st_mnem(uint8_t width) {
    static const char *const T[4] = { "sb", "sh", "sw", "sd" };
    uint32_t idx = (width == 1u) ? 0u : (width == 2u) ? 1u : (width == 4u) ? 2u : 3u;
    return T[idx];
}

static inline uint32_t rv_st_f3(uint8_t width) {
    return (width == 1u) ? 0u : (width == 2u) ? 1u : (width == 4u) ? 2u : 3u;
}

static inline const char *rv_fma_mnem(uint32_t aux_id) {
    static const char *const T[5] = { "fmadd", "fmadd", "fmsub", "fnmsub", "fnmadd" };
    return (aux_id <= 4u) ? T[aux_id] : "fmadd";
}

static inline uint32_t rv_fma_opcode(uint32_t aux_id) {
    static const uint8_t T[5] = { 0x43u, 0x43u, 0x47u, 0x4Bu, 0x4Fu };
    return (aux_id <= 4u) ? (uint32_t)T[aux_id] : 0x43u;
}

static inline const char *rv_fp_op_mnem(MOpcode op) {
    static const char *const T[MI_RV32_FLE - MI_RV32_FADD + 1u] = {
        [MI_RV32_FADD  - MI_RV32_FADD] = "fadd",
        [MI_RV32_FSUB  - MI_RV32_FADD] = "fsub",
        [MI_RV32_FMUL  - MI_RV32_FADD] = "fmul",
        [MI_RV32_FDIV  - MI_RV32_FADD] = "fdiv",
        [MI_RV32_FNEG  - MI_RV32_FADD] = "fneg",
        [MI_RV32_FABS  - MI_RV32_FADD] = "fabs",
        [MI_RV32_FSQRT - MI_RV32_FADD] = "fsqrt",
        [MI_RV32_FEQ   - MI_RV32_FADD] = "feq",
        [MI_RV32_FLT   - MI_RV32_FADD] = "flt",
        [MI_RV32_FLE   - MI_RV32_FADD] = "fle",
    };
    return (op >= MI_RV32_FADD && op <= MI_RV32_FLE) ? T[op - MI_RV32_FADD] : "fadd";
}

static inline const char *rv_fence_str(PirMemOrder ord) {
    switch (ord) {
        case PIR_ORDER_ACQUIRE: return "\tfence r, rw\n";
        case PIR_ORDER_RELEASE: return "\tfence rw, w\n";
        case PIR_ORDER_NONE:
        case PIR_ORDER_RELAXED: return NULL;
        case PIR_ORDER_ACQ_REL:
        case PIR_ORDER_SEQ_CST: return "\tfence rw, rw\n";
    }
    return NULL;
}

static inline uint32_t rv_rmw_alu_word(PirRmwOp rop, bool is_w,
                                       uint32_t rd, uint32_t rs1, uint32_t rs2) {
    uint32_t add_op = is_w ? 0x3Bu : 0x33u;
    switch (rop) {
        case PIR_RMW_ADD:  return rv_r(0x00u, rs2, rs1, 0u, rd, add_op);
        case PIR_RMW_SUB:  return rv_r(0x20u, rs2, rs1, 0u, rd, add_op);
        case PIR_RMW_AND:  return rv_r(0x00u, rs2, rs1, 7u, rd, 0x33u);
        case PIR_RMW_OR:   return rv_r(0x00u, rs2, rs1, 6u, rd, 0x33u);
        case PIR_RMW_XOR:  return rv_r(0x00u, rs2, rs1, 4u, rd, 0x33u);
        case PIR_RMW_XCHG: return rv_i(0, rs2, 0u, rd, 0x13u);
        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
            return 0u;
    }
    return 0u;
}

static inline const char *rv_rmw_alu_mnem(PirRmwOp rop, bool is_w) {
    switch (rop) {
        case PIR_RMW_ADD:  return is_w ? "addw" : "add";
        case PIR_RMW_SUB:  return is_w ? "subw" : "sub";
        case PIR_RMW_AND:  return "and";
        case PIR_RMW_OR:   return "or";
        case PIR_RMW_XOR:  return "xor";
        case PIR_RMW_XCHG:
        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
            return NULL;
    }
    return NULL;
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

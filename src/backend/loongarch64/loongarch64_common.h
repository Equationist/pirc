/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers & declarative instruction descriptor tables for
 * LoongArch64 assembly emitter and direct ELF64 encoder.
 * Single source of truth for scalar/FP/LSX mnemonics, binary opcodes,
 * lane/condition mapping, and conservative instruction word-count estimation.
 */

#ifndef PIR_BACKEND_LOONGARCH64_COMMON_H
#define PIR_BACKEND_LOONGARCH64_COMMON_H

#include "backend/isel_common.h"
#include "backend/mir.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LA64_BRANCH_RELAX_THRESHOLD 20000u

/* =========================================================================
 * Declarative Scalar & FP Instruction Table (Single Source of Truth)
 * ========================================================================= */

typedef enum {
    LA64_FMT_NONE = 0,
    LA64_FMT_3R_GP,     /* rd, rj, rk (GP) */
    LA64_FMT_2RI12_GP,  /* rd, rj, simm12 (GP) */
    LA64_FMT_2RI12U_GP, /* rd, rj, uimm12 (GP; mnem8/enc8 = 3R fallback via $t7) */
    LA64_FMT_SHIFT_GP,  /* rd, rj, ui5/ui6 (GP) */
    LA64_FMT_3R_FP,     /* fd, fj, fk (FP) */
    LA64_FMT_2R_FF,     /* fd, fj (FP <- FP) */
    LA64_FMT_2R_FG,     /* fd, rj (FP <- GP) */
    LA64_FMT_2R_GF,     /* rd, fj (GP <- FP) */
    LA64_FMT_MEM_FG,    /* fd, rj, simm12 (FP load/store) */
} La64DescFmt;

typedef struct {
    La64DescFmt fmt;
    const char *mnem4;  /* width == 4 (or always if mnem8 == NULL); imm form for 2RI12U */
    const char *mnem8;  /* width != 4 (NULL => use mnem4); 3R fallback for 2RI12U */
    uint32_t    enc4;   /* opcode bits for width == 4 (or always if enc8 == 0); imm form for 2RI12U */
    uint32_t    enc8;   /* opcode bits for width != 4 (0 => use enc4); 3R fallback for 2RI12U */
} La64SimpleDesc;

static inline const char *la64_desc_mnem(const La64SimpleDesc *d, uint8_t width) {
    return (width == 4u || !d->mnem8) ? d->mnem4 : d->mnem8;
}

static inline uint32_t la64_desc_enc(const La64SimpleDesc *d, uint8_t width) {
    return (width == 4u || d->enc8 == 0u) ? d->enc4 : d->enc8;
}

static inline const La64SimpleDesc *la64_lookup_simple(const MInst *ins) {
    static const La64SimpleDesc ROTR_DESC  = {
        LA64_FMT_3R_GP,    "rotr.w",  "rotr.d",  0x001B0000u, 0x001B8000u
    };
    static const La64SimpleDesc ROTRI_DESC = {
        LA64_FMT_SHIFT_GP, "rotri.w", "rotri.d", 0x004C8000u, 0x004D0000u
    };
    static const La64SimpleDesc TABLE[(unsigned)MI_RV32_UNIMP - (unsigned)MI_RV32_LI + 1u] = {
        [MI_RV32_FLD      - MI_RV32_LI] = { LA64_FMT_MEM_FG,   "fld.s",      "fld.d",      0x2B000000u, 0x2B800000u },
        [MI_RV32_FST      - MI_RV32_LI] = { LA64_FMT_MEM_FG,   "fst.s",      "fst.d",      0x2B400000u, 0x2BC00000u },
        [MI_RV32_ADD      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "add.w",      "add.d",      0x00100000u, 0x00108000u },
        [MI_RV32_ADDI     - MI_RV32_LI] = { LA64_FMT_2RI12_GP, "addi.w",     "addi.d",     0x02800000u, 0x02C00000u },
        [MI_RV32_SUB      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "sub.w",      "sub.d",      0x00110000u, 0x00118000u },
        [MI_RV32_MUL      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "mul.w",      "mul.d",      0x001C0000u, 0x001D8000u },
        [MI_RV32_MULH     - MI_RV32_LI] = { LA64_FMT_3R_GP,    "mulh.d",     NULL,         0x001E0000u, 0u          },
        [MI_RV32_MULHU    - MI_RV32_LI] = { LA64_FMT_3R_GP,    "mulh.du",    NULL,         0x001E8000u, 0u          },
        [MI_RV32_DIV      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "div.w",      "div.d",      0x00200000u, 0x00220000u },
        [MI_RV32_DIVU     - MI_RV32_LI] = { LA64_FMT_3R_GP,    "div.wu",     "div.du",     0x00210000u, 0x00230000u },
        [MI_RV32_REM      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "mod.w",      "mod.d",      0x00208000u, 0x00228000u },
        [MI_RV32_REMU     - MI_RV32_LI] = { LA64_FMT_3R_GP,    "mod.wu",     "mod.du",     0x00218000u, 0x00238000u },
        [MI_RV32_AND      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "and",        NULL,         0x00148000u, 0u          },
        [MI_RV32_ANDI     - MI_RV32_LI] = { LA64_FMT_2RI12U_GP,"andi",       "and",        0x03400000u, 0x00148000u },
        [MI_RV32_OR       - MI_RV32_LI] = { LA64_FMT_3R_GP,    "or",         NULL,         0x00150000u, 0u          },
        [MI_RV32_ORI      - MI_RV32_LI] = { LA64_FMT_2RI12U_GP,"ori",        "or",         0x03800000u, 0x00150000u },
        [MI_RV32_XOR      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "xor",        NULL,         0x00158000u, 0u          },
        [MI_RV32_XORI     - MI_RV32_LI] = { LA64_FMT_2RI12U_GP,"xori",       "xor",        0x03C00000u, 0x00158000u },
        [MI_RV32_SLL      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "sll.w",      "sll.d",      0x00170000u, 0x00188000u },
        [MI_RV32_SLLI     - MI_RV32_LI] = { LA64_FMT_SHIFT_GP, "slli.w",     "slli.d",     0x00408000u, 0x00410000u },
        [MI_RV32_SRL      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "srl.w",      "srl.d",      0x00178000u, 0x00190000u },
        [MI_RV32_SRLI     - MI_RV32_LI] = { LA64_FMT_SHIFT_GP, "srli.w",     "srli.d",     0x00448000u, 0x00450000u },
        [MI_RV32_SRA      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "sra.w",      "sra.d",      0x00180000u, 0x00198000u },
        [MI_RV32_SRAI     - MI_RV32_LI] = { LA64_FMT_SHIFT_GP, "srai.w",     "srai.d",     0x00488000u, 0x00490000u },
        [MI_RV32_SLT      - MI_RV32_LI] = { LA64_FMT_3R_GP,    "slt",        NULL,         0x00120000u, 0u          },
        [MI_RV32_SLTI     - MI_RV32_LI] = { LA64_FMT_2RI12_GP, "slti",       NULL,         0x02000000u, 0u          },
        [MI_RV32_SLTU     - MI_RV32_LI] = { LA64_FMT_3R_GP,    "sltu",       NULL,         0x00128000u, 0u          },
        [MI_RV32_SLTIU    - MI_RV32_LI] = { LA64_FMT_2RI12_GP, "sltui",      NULL,         0x02400000u, 0u          },
        [MI_RV32_FMV_RR   - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fmov.s",     "fmov.d",     0x01149400u, 0x01149800u },
        [MI_RV32_FMV_W_X  - MI_RV32_LI] = { LA64_FMT_2R_FG,    "movgr2fr.w", "movgr2fr.d", 0x0114A400u, 0x0114A800u },
        [MI_RV32_FMV_X_W  - MI_RV32_LI] = { LA64_FMT_2R_GF,    "movfr2gr.s", "movfr2gr.d", 0x0114B400u, 0x0114B800u },
        [MI_RV32_FADD     - MI_RV32_LI] = { LA64_FMT_3R_FP,    "fadd.s",     "fadd.d",     0x01008000u, 0x01010000u },
        [MI_RV32_FSUB     - MI_RV32_LI] = { LA64_FMT_3R_FP,    "fsub.s",     "fsub.d",     0x01028000u, 0x01030000u },
        [MI_RV32_FMUL     - MI_RV32_LI] = { LA64_FMT_3R_FP,    "fmul.s",     "fmul.d",     0x01048000u, 0x01050000u },
        [MI_RV32_FDIV     - MI_RV32_LI] = { LA64_FMT_3R_FP,    "fdiv.s",     "fdiv.d",     0x01068000u, 0x01070000u },
        [MI_RV32_FNEG     - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fneg.s",     "fneg.d",     0x01141400u, 0x01141800u },
        [MI_RV32_FABS     - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fabs.s",     "fabs.d",     0x01140400u, 0x01140800u },
        [MI_RV32_FSQRT    - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fsqrt.s",    "fsqrt.d",    0x01144400u, 0x01144800u },
        [MI_RV32_FCVT_S_D - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fcvt.s.d",   NULL,         0x01191800u, 0u          },
        [MI_RV32_FCVT_D_S - MI_RV32_LI] = { LA64_FMT_2R_FF,    "fcvt.d.s",   NULL,         0x01192400u, 0u          },
    };
    if (ins->op < MI_RV32_LI || ins->op > MI_RV32_UNIMP) return NULL;
    if (ins->op == MI_RV32_ADD && ins->aux_id == 1u &&
        ins->aux_width >= 1u && ins->aux_width <= 4u) {
        return NULL; /* alsl.w / alsl.d handled explicitly */
    }
    if (ins->op == MI_RV32_SRL  && ins->aux_id == 1u) return &ROTR_DESC;
    if (ins->op == MI_RV32_SRLI && ins->aux_id == 1u) return &ROTRI_DESC;
    const La64SimpleDesc *d = &TABLE[(unsigned)ins->op - (unsigned)MI_RV32_LI];
    return (d->fmt != LA64_FMT_NONE) ? d : NULL;
}

/* =========================================================================
 * Declarative LSX Vector Conversion & Arithmetic Tables
 * ========================================================================= */

typedef enum {
    LA64_VCVT_NONE = 0,
    LA64_VCVT_2R,       /* op vd, vs */
    LA64_VCVT_2R_IMM0,  /* op vd, vs, 0 (asm prints ", 0"; enc is 2R) */
    LA64_VCVT_3R_DUP,   /* op vd, vs, vs */
} La64VecCvtFmt;

typedef struct {
    La64VecCvtFmt fmt;
    const char   *mnem;
    uint32_t      enc;
} La64VecCvtDesc;

static inline const La64VecCvtDesc *la64_lookup_vec_cvt(PirVecCvtKind k) {
    static const La64VecCvtDesc TABLE[20] = {
        [PIR_VCVT_NONE]        = { LA64_VCVT_NONE,    NULL,             0u          },
        [PIR_VCVT_SEXT_B2H]    = { LA64_VCVT_2R_IMM0, "vsllwil.h.b",    0x73082000u },
        [PIR_VCVT_SEXT_H2W]    = { LA64_VCVT_2R_IMM0, "vsllwil.w.h",    0x73084000u },
        [PIR_VCVT_SEXT_W2D]    = { LA64_VCVT_2R_IMM0, "vsllwil.d.w",    0x73088000u },
        [PIR_VCVT_ZEXT_B2H]    = { LA64_VCVT_2R_IMM0, "vsllwil.hu.bu",  0x730C2000u },
        [PIR_VCVT_ZEXT_H2W]    = { LA64_VCVT_2R_IMM0, "vsllwil.wu.hu",  0x730C4000u },
        [PIR_VCVT_ZEXT_W2D]    = { LA64_VCVT_2R_IMM0, "vsllwil.du.wu",  0x730C8000u },
        [PIR_VCVT_TRUNC_H2B]   = { LA64_VCVT_3R_DUP,  "vpickev.b",      0x711E0000u },
        [PIR_VCVT_TRUNC_W2H]   = { LA64_VCVT_3R_DUP,  "vpickev.h",      0x711E8000u },
        [PIR_VCVT_TRUNC_D2W]   = { LA64_VCVT_3R_DUP,  "vpickev.w",      0x711F0000u },
        [PIR_VCVT_SITOFP_W2S]  = { LA64_VCVT_2R,      "vffint.s.w",     0x729E0000u },
        [PIR_VCVT_UITOFP_W2S]  = { LA64_VCVT_2R,      "vffint.s.wu",    0x729E0400u },
        [PIR_VCVT_SITOFP_D2D]  = { LA64_VCVT_2R,      "vffint.d.l",     0x729E0800u },
        [PIR_VCVT_UITOFP_D2D]  = { LA64_VCVT_2R,      "vffint.d.lu",    0x729E0C00u },
        [PIR_VCVT_FPTOSI_S2W]  = { LA64_VCVT_2R,      "vftintrz.w.s",   0x729E4800u },
        [PIR_VCVT_FPTOUI_S2W]  = { LA64_VCVT_2R,      "vftintrz.wu.s",  0x729E7000u },
        [PIR_VCVT_FPTOSI_D2D]  = { LA64_VCVT_2R,      "vftintrz.l.d",   0x729E4C00u },
        [PIR_VCVT_FPTOUI_D2D]  = { LA64_VCVT_2R,      "vftintrz.lu.d",  0x729E7400u },
        [PIR_VCVT_FPEXT_S2D]   = { LA64_VCVT_2R,      "vfcvtl.d.s",     0x729DF000u },
        [PIR_VCVT_FPTRUNC_D2S] = { LA64_VCVT_3R_DUP,  "vfcvt.s.d",      0x71468000u },
    };
    return ((unsigned)k < 20u) ? &TABLE[(unsigned)k] : &TABLE[0];
}

static inline uint32_t la64_vec_elem_idx(MVecArr arr) {
    uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
    if (eb == 1u) return 0u;
    if (eb == 2u) return 1u;
    if (eb == 8u) return 3u;
    return 2u;
}

static inline uint32_t la64_vec_lane_mask(uint32_t eidx) {
    static const uint32_t M[4] = { 15u, 7u, 3u, 1u };
    return M[eidx & 3u];
}

static inline char la64_vec_isuf(MVecArr arr) {
    static const char S[4] = { 'b', 'h', 'w', 'd' };
    return S[la64_vec_elem_idx(arr)];
}

static inline char la64_vec_fsuf(MVecArr arr) {
    return (pir_isel_vec_arr_elem_bytes(arr) == 8u) ? 'd' : 's';
}

typedef enum {
    LA64_VCMP_EQ = 0,
    LA64_VCMP_LT,
    LA64_VCMP_LE,
    LA64_VCMP_LTU,
    LA64_VCMP_LEU
} La64VecIcmpKind;

static inline La64VecIcmpKind la64_vec_icmp_info(MCond cc, bool *out_swap, bool *out_invert) {
    *out_swap   = false;
    *out_invert = false;
    switch ((unsigned)cc) {
        case MCOND_EQ: return LA64_VCMP_EQ;
        case MCOND_NE: *out_invert = true; return LA64_VCMP_EQ;
        case MCOND_LT: return LA64_VCMP_LT;
        case MCOND_LE: return LA64_VCMP_LE;
        case MCOND_GT: *out_swap = true; return LA64_VCMP_LT;
        case MCOND_GE: *out_swap = true; return LA64_VCMP_LE;
        case MCOND_CC: return LA64_VCMP_LTU;
        case MCOND_LS: return LA64_VCMP_LEU;
        case MCOND_HI: *out_swap = true; return LA64_VCMP_LTU;
        case MCOND_CS: *out_swap = true; return LA64_VCMP_LEU;
        default:       return LA64_VCMP_EQ;
    }
}

static inline void la64_vec_fcmp_info(MCond cc, bool unord, bool *out_swap,
                                      uint32_t *out_cond, const char **out_mnem) {
    bool swap = false;
    uint32_t cond = 0x04u;
    const char *mn = "ceq";
    switch ((unsigned)cc) {
        case MCOND_EQ: cond = unord ? 0x0Cu : 0x04u; mn = unord ? "cueq" : "ceq"; break;
        case MCOND_NE: cond = unord ? 0x18u : 0x10u; mn = unord ? "cune" : "cne"; break;
        case MCOND_LT: cond = unord ? 0x0Au : 0x02u; mn = unord ? "cult" : "clt"; break;
        case MCOND_LE: cond = unord ? 0x0Eu : 0x06u; mn = unord ? "cule" : "cle"; break;
        case MCOND_GT: cond = unord ? 0x0Au : 0x02u; mn = unord ? "cult" : "clt"; swap = true; break;
        case MCOND_GE: cond = unord ? 0x0Eu : 0x06u; mn = unord ? "cule" : "cle"; swap = true; break;
        default: break;
    }
    if (out_swap) *out_swap = swap;
    if (out_cond) *out_cond = cond;
    if (out_mnem) *out_mnem = mn;
}

/* Conservative upper bound on 32-bit instruction words emitted for `ins`. */
static inline uint32_t la64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FCVT_WU_F:
            return 32u;
        case MI_RV32_SWITCH_TBL:
            return 14u;
        case MI_VEC_SHUFFLE: {
            int64_t lo = ins->ops[3].u.imm;
            int64_t hi = ins->ops[4].u.imm;
            if (lo == hi) return (lo == 0) ? 2u : 6u;
            if (lo == 0 || hi == 0) return 7u;
            return 11u;
        }
        case MI_RV32_FCVT_F_WU:
            return 10u;
        case MI_VEC_LD:
        case MI_VEC_ST: {
            int64_t d = ins->ops[2].u.imm;
            return (d >= -2048 && d <= 2047) ? 1u : 6u;
        }
        case MI_VEC_INSERT:
            return 3u;
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 7u;
        }
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            int64_t imm = ins->ops[2].u.imm;
            return (imm >= 0 && imm <= 4095) ? 1u : 5u;
        }
        case MI_RV32_LI:
            return 4u;
        case MI_RV32_TLS_ADDR:
            return 3u;
        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE:
        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_W_F:
        case MI_RV32_BCC:
        case MI_VEC_CMP:
        case MI_VEC_FROM_GP:
            return 2u;
        default:
            return 1u;
    }
}

#endif /* PIR_BACKEND_LOONGARCH64_COMMON_H */

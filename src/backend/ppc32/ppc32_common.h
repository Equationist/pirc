/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_PPC32_COMMON_H
#define PIR_BACKEND_PPC32_COMMON_H

/*
 * Shared PowerPC (PPC32 SysV SVR4 & PPC64 ELFv2 LE/BE) helpers:
 *   - Fixed-width 32-bit instruction format encoders & common instruction constants
 *   - Declarative scalar ALU, FP, FMA, atomic RMW, and VSX/VMX descriptor tables
 *   - PPC32 post-RA register use/def, CR0 liveness & record-form peephole matcher
 *   - Conservative instruction-word upper bounds for branch relaxation
 */

#include "backend/isel_common.h"
#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* =========================================================================
 * Register Number Helpers & Masks
 * ========================================================================= */

typedef struct {
    uint32_t gp;
    uint32_t fp;
} PpcLiveMask;

/* Callee-saved GP: r14..r31, plus r1 (sp). */
#define PPC_CALLEE_GP_MASK (0xFFFFC000u | (1u << 1u))
/* Callee-saved FP: f14..f31. */
#define PPC_CALLEE_FP_MASK (0xFFFFC000u)
/* Caller-saved GP clobbered by calls: r0, r3..r12. */
#define PPC_CALL_CLOB_GP   ((1u << 0u) | 0x00001FF8u)
/* Caller-saved FP clobbered by calls: f0..f13. */
#define PPC_CALL_CLOB_FP   (0x00003FFFu)
/* Call argument registers: r3..r10, f1..f8, plus r1 (sp). */
#define PPC_CALL_ARG_GP    (0x000007F8u | (1u << 1u))
#define PPC_CALL_ARG_FP    (0x000001FEu)

static inline uint32_t ppc32_gp_num(MPReg p) {
    return (uint32_t)(ppc_reg_num(p) & 31u);
}

static inline uint32_t ppc32_fp_num(MPReg p) {
    return (uint32_t)(ppc_reg_num(p) & 31u);
}

/* =========================================================================
 * Core PowerPC 32-bit Instruction Word Builders (Shared by PPC32 & PPC64)
 * ========================================================================= */

#define PPC_INSN_NOP       0x60000000u /* ori 0, 0, 0 */
#define PPC_INSN_SYNC      0x7C0004ACu
#define PPC_INSN_LWSYNC    0x7C2004ACu
#define PPC_INSN_ISYNC     0x4C00012Cu
#define PPC_INSN_BLR       0x4E800020u
#define PPC_INSN_BCTR      0x4E800420u
#define PPC_INSN_BCTRL     0x4E800421u
#define PPC_INSN_TRAP      0x7FE00008u /* tw 31, 0, 0 */
#define PPC_INSN_CRXOR_6   0x4CC63182u /* crxor 6, 6, 6 */
#define PPC_INSN_CREQV_6   0x4CC63242u /* creqv 6, 6, 6 */

static inline uint32_t ppc_d(uint32_t op, uint32_t rd_rs, uint32_t ra, int32_t imm16) {
    return ((op & 0x3Fu) << 26u)
         | ((rd_rs & 0x1Fu) << 21u)
         | ((ra & 0x1Fu) << 16u)
         | ((uint32_t)imm16 & 0xFFFFu);
}

static inline uint32_t ppc_ds(uint32_t op, uint32_t rt, uint32_t ra, int32_t disp, uint32_t xo) {
    return ((op & 0x3Fu) << 26u)
         | ((rt & 0x1Fu) << 21u)
         | ((ra & 0x1Fu) << 16u)
         | ((uint32_t)disp & 0xFFFCu)
         | (xo & 3u);
}

static inline uint32_t ppc_x(uint32_t op, uint32_t a, uint32_t b, uint32_t c,
                             uint32_t xo, uint32_t rc) {
    return ((op & 0x3Fu) << 26u)
         | ((a & 0x1Fu) << 21u)
         | ((b & 0x1Fu) << 16u)
         | ((c & 0x1Fu) << 11u)
         | ((xo & 0x3FFu) << 1u)
         | (rc & 1u);
}

static inline uint32_t ppc_a(uint32_t op, uint32_t frd, uint32_t fra, uint32_t frb,
                             uint32_t frc, uint32_t xo, uint32_t rc) {
    return ((op & 0x3Fu) << 26u)
         | ((frd & 0x1Fu) << 21u)
         | ((fra & 0x1Fu) << 16u)
         | ((frb & 0x1Fu) << 11u)
         | ((frc & 0x1Fu) << 6u)
         | ((xo & 0x1Fu) << 1u)
         | (rc & 1u);
}

static inline uint32_t ppc_m(uint32_t op, uint32_t rs, uint32_t ra, uint32_t sh,
                             uint32_t mb, uint32_t me, uint32_t rc) {
    return ((op & 0x3Fu) << 26u)
         | ((rs & 0x1Fu) << 21u)
         | ((ra & 0x1Fu) << 16u)
         | ((sh & 0x1Fu) << 11u)
         | ((mb & 0x1Fu) << 6u)
         | ((me & 0x1Fu) << 1u)
         | (rc & 1u);
}

static inline uint32_t ppc_md(uint32_t rs, uint32_t ra, uint32_t sh, uint32_t m_bit, uint32_t xo) {
    uint32_t sh_lo = sh & 31u, sh_hi = (sh >> 5u) & 1u;
    uint32_t m_enc = ((m_bit & 31u) << 1u) | ((m_bit >> 5u) & 1u);
    return (30u << 26u) | ((rs & 31u) << 21u) | ((ra & 31u) << 16u) | (sh_lo << 11u)
         | (m_enc << 5u) | ((xo & 7u) << 2u) | (sh_hi << 1u);
}

static inline uint32_t ppc_i(int32_t delta, uint32_t lk) {
    return (18u << 26u) | ((uint32_t)delta & 0x03FFFFFCu) | (lk & 1u);
}

static inline uint32_t ppc_b(uint32_t bo, uint32_t bi, int32_t delta) {
    return (16u << 26u)
         | ((bo & 0x1Fu) << 21u)
         | ((bi & 0x1Fu) << 16u)
         | ((uint32_t)delta & 0xFFFCu);
}

static inline uint32_t ppc_vx(uint32_t vt, uint32_t va, uint32_t vb, uint32_t xo) {
    return (4u << 26u) | ((vt & 31u) << 21u) | ((va & 31u) << 16u)
         | ((vb & 31u) << 11u) | (xo & 0x7FFu);
}

static inline uint32_t ppc_va(uint32_t vt, uint32_t va, uint32_t vb, uint32_t vc, uint32_t xo) {
    return (4u << 26u) | ((vt & 31u) << 21u) | ((va & 31u) << 16u)
         | ((vb & 31u) << 11u) | ((vc & 31u) << 6u) | (xo & 0x3Fu);
}

static inline uint32_t ppc_xx1(uint32_t xs, uint32_t ra, uint32_t rb, uint32_t xo) {
    return (31u << 26u) | ((xs & 31u) << 21u) | ((ra & 31u) << 16u) | ((rb & 31u) << 11u)
         | ((xo & 0x3FFu) << 1u) | ((xs >> 5u) & 1u);
}

static inline uint32_t ppc_xx2(uint32_t xt, uint32_t xb, uint32_t xo) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xb & 31u) << 11u) | ((xo & 0x1FFu) << 2u)
         | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}

static inline uint32_t ppc_xx3(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t xo) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xa & 31u) << 16u) | ((xb & 31u) << 11u)
         | ((xo & 0xFFu) << 3u) | (((xa >> 5u) & 1u) << 2u)
         | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}

static inline uint32_t ppc_xx4(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t xc) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xa & 31u) << 16u) | ((xb & 31u) << 11u)
         | ((xc & 31u) << 6u) | (3u << 4u) | (((xc >> 5u) & 1u) << 3u)
         | (((xa >> 5u) & 1u) << 2u) | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}

static inline uint32_t ppc_xxpermdi(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t dm) {
    return ppc_xx3(xt, xa, xb, 10u | ((dm & 3u) << 5u));
}

static inline uint32_t ppc_xxsldwi(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t shw) {
    return ppc_xx3(xt, xa, xb, 2u | ((shw & 3u) << 5u));
}

/* CR0 bits: 0=LT, 1=GT, 2=EQ, 3=SO/UN. BO=12 (true), BO=4 (false). Inverted BO = bo ^ 8u. */
static inline void ppc_cond_bo_bi(MCond c, uint32_t *out_bo, uint32_t *out_bi) {
    switch (c) {
        case MCOND_EQ:                               *out_bo = 12u; *out_bi = 2u; return;
        case MCOND_NE:                               *out_bo = 4u;  *out_bi = 2u; return;
        case MCOND_LT: case MCOND_CC: case MCOND_MI: *out_bo = 12u; *out_bi = 0u; return;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: *out_bo = 4u;  *out_bi = 0u; return;
        case MCOND_GT: case MCOND_HI:                *out_bo = 12u; *out_bi = 1u; return;
        case MCOND_LE: case MCOND_LS:                *out_bo = 4u;  *out_bi = 1u; return;
        case MCOND_VS: case MCOND_P:                 *out_bo = 12u; *out_bi = 3u; return;
        case MCOND_VC: case MCOND_NP:                *out_bo = 4u;  *out_bi = 3u; return;
    }
    *out_bo = 12u;
    *out_bi = 2u;
}

static inline void ppc_setcc_rot_inv(MCond c, uint32_t *out_rot, bool *out_inv) {
    switch (c) {
        case MCOND_LT: case MCOND_CC: case MCOND_MI: *out_rot = 1u; *out_inv = false; return;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: *out_rot = 1u; *out_inv = true;  return;
        case MCOND_GT: case MCOND_HI:                *out_rot = 2u; *out_inv = false; return;
        case MCOND_LE: case MCOND_LS:                *out_rot = 2u; *out_inv = true;  return;
        case MCOND_EQ:                               *out_rot = 3u; *out_inv = false; return;
        case MCOND_NE:                               *out_rot = 3u; *out_inv = true;  return;
        case MCOND_VS: case MCOND_P:                 *out_rot = 4u; *out_inv = false; return;
        case MCOND_VC: case MCOND_NP:                *out_rot = 4u; *out_inv = true;  return;
    }
    *out_rot = 3u;
    *out_inv = false;
}

/* =========================================================================
 * Declarative Scalar ALU, FP, FMA & Atomic RMW Descriptor Tables
 * ========================================================================= */

typedef struct {
    const char *mn32;
    const char *mn64;
    uint16_t    xo32;
    uint16_t    xo64;
    bool        is_xo_form; /* true: rd@21,ra@16,rb@11; false: rs@21,ra_dst@16,rb@11 */
} PpcAlu3Desc;

static inline const PpcAlu3Desc *ppc_lookup_alu3(const MInst *ins) {
    static const PpcAlu3Desc ANDC_DESC = { "andc", "andc", 60u, 60u, false };
    static const PpcAlu3Desc T[13] = {
        { "add",    "add",    266u, 266u, true  }, /* 0: ADD */
        { "mullw",  "mulld",  235u, 233u, true  }, /* 1: MULLW */
        { "mulhw",  "mulhd",   75u,  73u, true  }, /* 2: MULHW */
        { "mulhwu", "mulhdu",  11u,   9u, true  }, /* 3: MULHWU */
        { "divw",   "divd",   491u, 489u, true  }, /* 4: DIVW */
        { "divwu",  "divdu",  459u, 457u, true  }, /* 5: DIVWU */
        { "and",    "and",     28u,  28u, false }, /* 6: AND */
        { "or",     "or",     444u, 444u, false }, /* 7: OR */
        { "xor",    "xor",    316u, 316u, false }, /* 8: XOR */
        { "nor",    "nor",    124u, 124u, false }, /* 9: NOR */
        { "slw",    "sld",     24u,  27u, false }, /* 10: SLW */
        { "srw",    "srd",    536u, 539u, false }, /* 11: SRW */
        { "sraw",   "srad",   792u, 794u, false }, /* 12: SRAW */
    };
    switch ((unsigned)ins->op) {
        case MI_PPC_ADD:    return &T[0];
        case MI_PPC_MULLW:  return &T[1];
        case MI_PPC_MULHW:  return &T[2];
        case MI_PPC_MULHWU: return &T[3];
        case MI_PPC_DIVW:   return &T[4];
        case MI_PPC_DIVWU:  return &T[5];
        case MI_PPC_AND:    return (ins->aux_id == 1u) ? &ANDC_DESC : &T[6];
        case MI_PPC_OR:     return &T[7];
        case MI_PPC_XOR:    return &T[8];
        case MI_PPC_NOR:    return &T[9];
        case MI_PPC_SLW:    return (ins->aux_id == 1u) ? NULL : &T[10];
        case MI_PPC_SRW:    return &T[11];
        case MI_PPC_SRAW:   return &T[12];
        default:            return NULL;
    }
}

typedef struct {
    const char *mn_s;
    const char *mn_d;
    uint16_t    xo;
    bool        uses_frc; /* true for fmul/fmuls */
} PpcFpBinDesc;

static inline const PpcFpBinDesc *ppc_lookup_fp_bin(MOpcode op) {
    static const PpcFpBinDesc T[4] = {
        { "fadds", "fadd", 21u, false },
        { "fsubs", "fsub", 20u, false },
        { "fmuls", "fmul", 25u, true  },
        { "fdivs", "fdiv", 18u, false },
    };
    switch ((unsigned)op) {
        case MI_PPC_FADD: return &T[0];
        case MI_PPC_FSUB: return &T[1];
        case MI_PPC_FMUL: return &T[2];
        case MI_PPC_FDIV: return &T[3];
        default:          return NULL;
    }
}

typedef struct {
    const char *mn_s;
    const char *mn_d;
    uint16_t    xo;
} PpcFmaddDesc;

static inline const PpcFmaddDesc *ppc_lookup_fmadd(uint32_t aux_id) {
    static const PpcFmaddDesc T[4] = {
        { "fmadds",  "fmadd",  29u },
        { "fmsubs",  "fmsub",  28u },
        { "fnmadds", "fnmadd", 31u },
        { "fnmsubs", "fnmsub", 30u },
    };
    return &T[(aux_id < 4u) ? aux_id : 0u];
}

typedef struct {
    const char *mnem;
    uint8_t     op;
    uint16_t    xo;
    uint8_t     reg_mode; /* 0: fp<-fp, 1: mtfprd (fp<-gp), 2: mffprd (gp<-fp) */
} PpcFctiwzDesc;

static inline const PpcFctiwzDesc *ppc64_lookup_fctiwz(uint32_t aux_id) {
    static const PpcFctiwzDesc T[9] = {
        { "fcfid",   63u, 846u, 0u },
        { "fcfids",  59u, 846u, 0u },
        { "fcfidu",  63u, 974u, 0u },
        { "fcfidus", 59u, 974u, 0u },
        { "fctidz",  63u, 815u, 0u },
        { "fctiduz", 63u, 943u, 0u },
        { "mtfprd",  31u, 179u, 1u },
        { "mffprd",  31u,  51u, 2u },
        { "fctiwz",  63u,  15u, 0u },
    };
    return &T[(aux_id < 8u) ? aux_id : 8u];
}

static inline void ppc_emit_rmw_alu_asm(FILE *out, PirRmwOp rop,
                                        unsigned dst, unsigned old_r, unsigned val_r) {
    switch (rop) {
        case PIR_RMW_ADD:  fprintf(out, "\tadd %u, %u, %u\n",  dst, old_r, val_r); break;
        case PIR_RMW_SUB:  fprintf(out, "\tsubf %u, %u, %u\n", dst, val_r, old_r); break;
        case PIR_RMW_AND:  fprintf(out, "\tand %u, %u, %u\n",  dst, old_r, val_r); break;
        case PIR_RMW_OR:   fprintf(out, "\tor %u, %u, %u\n",   dst, old_r, val_r); break;
        case PIR_RMW_XOR:  fprintf(out, "\txor %u, %u, %u\n",  dst, old_r, val_r); break;
        case PIR_RMW_XCHG: fprintf(out, "\tmr %u, %u\n",       dst, val_r);        break;
        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
    }
}

static inline uint32_t ppc_rmw_alu_word(PirRmwOp rop, uint32_t dst, uint32_t old_r, uint32_t val_r) {
    switch (rop) {
        case PIR_RMW_ADD:  return ppc_x(31u, dst, old_r, val_r, 266u, 0u);
        case PIR_RMW_SUB:  return ppc_x(31u, dst, val_r, old_r, 40u,  0u);
        case PIR_RMW_AND:  return ppc_x(31u, old_r, dst, val_r, 28u,  0u);
        case PIR_RMW_OR:   return ppc_x(31u, old_r, dst, val_r, 444u, 0u);
        case PIR_RMW_XOR:  return ppc_x(31u, old_r, dst, val_r, 316u, 0u);
        case PIR_RMW_XCHG: return ppc_x(31u, val_r, dst, val_r, 444u, 0u);
        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: return 0u;
    }
    return 0u;
}

/* =========================================================================
 * PPC32 Register Use/Def & CR0 Record-Form Peephole Helpers
 * ========================================================================= */

static inline PpcLiveMask ppc32_ret_live_mask(const MFunc *mf) {
    PpcLiveMask m;
    /* Keep sp and callee-saved registers live at blr so epilogue restores are never dead. */
    m.gp = PPC_CALLEE_GP_MASK;
    m.fp = PPC_CALLEE_FP_MASK;
    if (!mf->pir_fn) {
        m.gp |= (1u << 3u) | (1u << 4u);
        m.fp |= (1u << 1u);
        return m;
    }
    if (mf->pir_fn->ret_count >= 2u || mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        m.gp |= 0x000007F8u;
        m.fp |= (1u << 1u) | (1u << 2u);
        return m;
    }
    PirType rt = mf->pir_fn->ret_type;
    if (rt.kind == PIR_TYPE_SCALAR) {
        switch (rt.u.scalar) {
            case PIR_SCALAR_VOID:
                return m;
            case PIR_SCALAR_F16:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_F64:
                m.fp |= (1u << 1u);
                return m;
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_VALIST:
                m.gp |= (1u << 3u);
                return m;
            case PIR_SCALAR_I64:
                m.gp |= (1u << 3u) | (1u << 4u);
                return m;
            case PIR_SCALAR_I128:
                m.gp |= 0x00000078u;
                return m;
        }
    }
    m.gp |= 0x000007F8u;
    m.fp |= (1u << 1u) | (1u << 2u);
    return m;
}

static inline bool ppc32_inst_reads_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_BC:
            return ins->aux_id == 0u; /* aux_id == 1 is bdnz (CTR, not CR0) */
        case MI_PPC_SETCC:
        case MI_PPC_CROR:
            return true;
        default:
            return false;
    }
}

static inline bool ppc32_inst_writes_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ANDI:
        case MI_PPC_CMPW:
        case MI_PPC_CMPWI:
        case MI_PPC_CMPLW:
        case MI_PPC_CMPLWI:
        case MI_PPC_FCMPU:
        case MI_PPC_CROR:
        case MI_PPC_CALL:
        case MI_PPC_CALL_IND:
        case MI_PPC_ATOMIC_RMW:
        case MI_PPC_ATOMIC_CAS:
        case MI_PPC_SWITCH_TBL:
            return true;
        default:
            return false;
    }
}

static inline void ppc32_inst_use_def(const MInst *ins, const MFunc *mf,
                                      PpcLiveMask *out_use, PpcLiveMask *out_def) {
    uint32_t ugp = 0u, ufp = 0u, dgp = 0u, dfp = 0u;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_PPC_B:
        case MI_PPC_BC:
        case MI_PPC_CROR:
        case MI_PPC_SYNC:
        case MI_PPC_TRAP:
            break;

        case MI_PPC_RET: {
            PpcLiveMask rm = ppc32_ret_live_mask(mf);
            ugp = rm.gp;
            ufp = rm.fp;
            break;
        }

        case MI_PPC_LI:
        case MI_PPC_MFLR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_SETCC:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MTLR:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
                ugp |= (1u << 1u);
            } else {
                ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
                dgp |= (1u << 1u);
            }
            break;

        case MI_PPC_STWU:
            ugp |= (1u << 1u);
            dgp |= (1u << 1u);
            break;

        case MI_PPC_MR:
        case MI_PPC_NEG:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_T2_BITOP:
        case MI_PPC_ADDI:
        case MI_PPC_MULLI:
        case MI_PPC_ANDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADD:   case MI_PPC_SUB:   case MI_PPC_MULLW:
        case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR: case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_LD:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->ops[2].kind == MOP_PREG) ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            if (ins->aux_id == 2u) dgp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ST:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->ops[2].kind == MOP_PREG) ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            if (ins->aux_id == 2u) dgp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FLD:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->ops[2].kind == MOP_PREG) ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_FST:
            ufp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->ops[2].kind == MOP_PREG) ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_LOAD_IMM_FP:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            dgp |= (1u << 12u); /* clobbers r12 */
            break;

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[2].u.preg));
            break;

        case MI_T2_FMADD:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[2].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[3].u.preg));
            break;

        case MI_PPC_FCMPU:
            ufp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CALL:
            ugp |= PPC_CALL_ARG_GP;
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_CALL_IND:
            ugp |= PPC_CALL_ARG_GP | (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_ATOMIC_RMW:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg)) | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg)) | (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_ATOMIC_CAS:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg)) | (1u << ppc32_gp_num(ins->ops[1].u.preg))
                 | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg)) | (1u << ppc32_gp_num(ins->ops[3].u.preg))
                 | (1u << ppc32_gp_num(ins->ops[4].u.preg));
            break;

        case MI_PPC_SWITCH_TBL:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            dgp |= (1u << 11u) | (1u << 12u);
            break;

        default:
            ugp = 0xFFFFFFFFu;
            ufp = 0xFFFFFFFFu;
            break;
    }
    out_use->gp = ugp;
    out_use->fp = ufp;
    out_def->gp = dgp;
    out_def->fp = dfp;
}

static inline bool ppc32_can_record_form(const MInst *ins, uint32_t *out_rd) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ADDI:
            if (ppc32_gp_num(ins->ops[1].u.preg) == 0u) return false;
            *out_rd = ppc32_gp_num(ins->ops[0].u.preg);
            return true;
        case MI_PPC_ADD:   case MI_PPC_SUB:   case MI_PPC_NEG:   case MI_PPC_MULLW:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR:   case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW:
        case MI_PPC_SLWI:  case MI_PPC_SRWI:  case MI_PPC_SRAWI:
        case MI_PPC_EXTSB: case MI_PPC_EXTSH:
            *out_rd = ppc32_gp_num(ins->ops[0].u.preg);
            return true;
        default:
            return false;
    }
}

typedef struct {
    bool     valid;
    bool     nonneg;
    uint32_t reg;
} Ppc32Cr0State;

/* Shared PPC32 CR0 record-form & redundant `cmpwi/cmplwi 0` peephole step.
 * Returns true if insts[*j] should be skipped (redundant compare against 0).
 * Otherwise sets *out_record_dot (advancing *j by 1 when fusing a trailing
 * `cmpwi 0, rd, 0` into record-form `.`) and updates *st. */
static inline bool ppc32_step_cr0_peephole(const MFunc *mf, const MInst *insts,
                                           uint32_t len, uint32_t *j,
                                           Ppc32Cr0State *st, bool *out_record_dot) {
    uint32_t idx = *j;
    const MInst *ins = &insts[idx];
    *out_record_dot = false;
    if (st->valid &&
        ((ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0 &&
          ppc32_gp_num(ins->ops[0].u.preg) == st->reg) ||
         (st->nonneg && ins->op == MI_PPC_CMPLWI && ins->ops[1].u.imm == 0 &&
          ppc32_gp_num(ins->ops[0].u.preg) == st->reg))) {
        return true;
    }
    uint32_t rd = 32u;
    if (idx + 1u < len && ppc32_can_record_form(ins, &rd) &&
        insts[idx + 1u].op == MI_PPC_CMPWI && insts[idx + 1u].ops[1].u.imm == 0 &&
        ppc32_gp_num(insts[idx + 1u].ops[0].u.preg) == rd) {
        *out_record_dot = true;
        st->valid  = true;
        st->nonneg = false;
        st->reg    = rd;
        *j = idx + 1u;
        return false;
    }
    if (ins->op == MI_PPC_ANDI) {
        st->valid  = true;
        st->nonneg = true;
        st->reg    = ppc32_gp_num(ins->ops[0].u.preg);
    } else if (ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0) {
        st->valid  = true;
        st->nonneg = false;
        st->reg    = ppc32_gp_num(ins->ops[0].u.preg);
    } else if (ppc32_inst_writes_cr0(ins)) {
        st->valid = false;
    } else if (st->valid) {
        PpcLiveMask iu, id;
        ppc32_inst_use_def(ins, mf, &iu, &id);
        if ((id.gp & (1u << st->reg)) != 0u) st->valid = false;
    }
    return false;
}

static inline uint32_t ppc32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS || ins->op == MI_PPC_ATOMIC_RMW) return 28u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 14u;
    if (ins->op == MI_PPC_SETCC || ins->op == MI_PPC_CALL_IND) return 3u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_LOAD_IMM_FP ||
        ins->op == MI_PPC_LD || ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

static inline uint32_t ppc64_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS) return 30u;
    if (ins->op == MI_PPC_ATOMIC_RMW) return 24u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 22u;
    if (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_TO_GP) return 16u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_CALL_IND) return 5u;
    if (ins->op == MI_PPC_SETCC) return 3u;
    if (ins->op == MI_PPC_SYM_ADDR || ins->op == MI_PPC_TLS_ADDR ||
        ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_LD ||
        ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

/* =========================================================================
 * Declarative PPC64 POWER8 VMX/VSX Vector Descriptor Tables
 * ========================================================================= */

typedef struct {
    const char *mn;
    uint16_t    xo;
} Ppc64VecOpDesc;

static inline uint32_t ppc64_vec_eb_idx(uint8_t eb) {
    return (eb == 1u) ? 0u : (eb == 2u) ? 1u : (eb == 4u) ? 2u : 3u;
}

static inline const Ppc64VecOpDesc *ppc64_lookup_vec_vx3(MOpcode op, uint8_t eb) {
    static const Ppc64VecOpDesc ADD_T[4] = {
        { "vaddubm",   0u }, { "vadduhm",   64u }, { "vadduwm",  128u }, { "vaddudm",  192u }
    };
    static const Ppc64VecOpDesc SUB_T[4] = {
        { "vsububm", 1024u }, { "vsubuhm", 1088u }, { "vsubuwm", 1152u }, { "vsubudm", 1216u }
    };
    static const Ppc64VecOpDesc SHL_T[4] = {
        { "vslb",  260u }, { "vslh",  324u }, { "vslw",  388u }, { "vsld", 1476u }
    };
    static const Ppc64VecOpDesc SHR_T[4] = {
        { "vsrb",  516u }, { "vsrh",  580u }, { "vsrw",  644u }, { "vsrd", 1732u }
    };
    static const Ppc64VecOpDesc SAR_T[4] = {
        { "vsrab", 772u }, { "vsrah", 836u }, { "vsraw", 900u }, { "vsrad", 964u }
    };
    static const Ppc64VecOpDesc BIT_T[3] = {
        { "vand", 1028u }, { "vor", 1156u }, { "vxor", 1220u }
    };
    uint32_t es = ppc64_vec_eb_idx(eb);
    switch ((unsigned)op) {
        case MI_VEC_ADD: return &ADD_T[es];
        case MI_VEC_SUB: return &SUB_T[es];
        case MI_VEC_SHL: return &SHL_T[es];
        case MI_VEC_SHR: return &SHR_T[es];
        case MI_VEC_SAR: return &SAR_T[es];
        case MI_VEC_AND: return &BIT_T[0];
        case MI_VEC_OR:  return &BIT_T[1];
        case MI_VEC_XOR: return &BIT_T[2];
        default:         return NULL;
    }
}

typedef struct {
    const char *mn;
    uint16_t    xo;
    bool        is_xx2; /* false: xx3 (3-op), true: xx2 (2-op) */
} Ppc64VecFpDesc;

static inline const Ppc64VecFpDesc *ppc64_lookup_vec_fp(MOpcode op, bool dp) {
    static const Ppc64VecFpDesc T[8][2] = {
        { { "xvaddsp",    64u, false }, { "xvadddp",    96u, false } },
        { { "xvsubsp",    72u, false }, { "xvsubdp",   104u, false } },
        { { "xvmulsp",    80u, false }, { "xvmuldp",   112u, false } },
        { { "xvdivsp",    88u, false }, { "xvdivdp",   120u, false } },
        { { "xvmaddasp",  65u, false }, { "xvmaddadp",  97u, false } },
        { { "xvnegsp",   441u, true  }, { "xvnegdp",   505u, true  } },
        { { "xvabssp",   409u, true  }, { "xvabsdp",   473u, true  } },
        { { "xvsqrtsp",  139u, true  }, { "xvsqrtdp",  203u, true  } },
    };
    uint32_t di = dp ? 1u : 0u;
    switch ((unsigned)op) {
        case MI_VEC_FADD:  return &T[0][di];
        case MI_VEC_FSUB:  return &T[1][di];
        case MI_VEC_FMUL:  return &T[2][di];
        case MI_VEC_FDIV:  return &T[3][di];
        case MI_VEC_FMA:   return &T[4][di];
        case MI_VEC_FNEG:  return &T[5][di];
        case MI_VEC_FABS:  return &T[6][di];
        case MI_VEC_FSQRT: return &T[7][di];
        default:           return NULL;
    }
}

typedef struct {
    const char *mn;
    uint16_t    xo;
    bool        swap_ab;
    bool        invert;
} Ppc64VecCmpDesc;

static inline Ppc64VecCmpDesc ppc64_vec_cmp_desc(MCond cc, uint8_t eb) {
    static const Ppc64VecOpDesc EQ_T[4] = {
        { "vcmpequb",   6u }, { "vcmpequh",  70u }, { "vcmpequw", 134u }, { "vcmpequd", 199u }
    };
    static const Ppc64VecOpDesc GS_T[4] = {
        { "vcmpgtsb", 774u }, { "vcmpgtsh", 838u }, { "vcmpgtsw", 902u }, { "vcmpgtsd", 967u }
    };
    static const Ppc64VecOpDesc GU_T[4] = {
        { "vcmpgtub", 518u }, { "vcmpgtuh", 582u }, { "vcmpgtuw", 646u }, { "vcmpgtud", 711u }
    };
    uint32_t es = ppc64_vec_eb_idx(eb);
    const Ppc64VecOpDesc *op = &EQ_T[es];
    bool swap = false, inv = false;
    switch (cc) {
        case MCOND_EQ: case MCOND_VS: case MCOND_VC: case MCOND_P: case MCOND_NP:
            op = &EQ_T[es]; break;
        case MCOND_NE:
            op = &EQ_T[es]; inv = true; break;
        case MCOND_GT:
            op = &GS_T[es]; break;
        case MCOND_LT: case MCOND_MI:
            op = &GS_T[es]; swap = true; break;
        case MCOND_GE: case MCOND_PL:
            op = &GS_T[es]; swap = true; inv = true; break;
        case MCOND_LE:
            op = &GS_T[es]; inv = true; break;
        case MCOND_HI:
            op = &GU_T[es]; break;
        case MCOND_CC:
            op = &GU_T[es]; swap = true; break;
        case MCOND_CS:
            op = &GU_T[es]; swap = true; inv = true; break;
        case MCOND_LS:
            op = &GU_T[es]; inv = true; break;
    }
    Ppc64VecCmpDesc r = { op->mn, op->xo, swap, inv };
    return r;
}

typedef struct {
    const char *mn;
    uint16_t    xo;
    bool        swap_ab;
    uint8_t     mode; /* 0: plain, 1: xxlnor, 2: ONE (gt|gt), 3: UEQ (~(gt|gt)) */
} Ppc64VecFcmpDesc;

static inline Ppc64VecFcmpDesc ppc64_vec_fcmp_desc(MCond cc, bool unord, bool dp) {
    const char *eq_m = dp ? "xvcmpeqdp" : "xvcmpeqsp";
    const char *gt_m = dp ? "xvcmpgtdp" : "xvcmpgtsp";
    const char *ge_m = dp ? "xvcmpgedp" : "xvcmpgesp";
    uint16_t eq_x = dp ? 99u : 67u;
    uint16_t gt_x = dp ? 107u : 75u;
    uint16_t ge_x = dp ? 115u : 83u;
    Ppc64VecFcmpDesc r = { gt_m, gt_x, false, unord ? 3u : 2u };
    if (!unord) {
        switch ((unsigned)cc) {
            case MCOND_EQ: r.mn = eq_m; r.xo = eq_x; r.mode = 0u; break;
            case MCOND_GT: r.mn = gt_m; r.xo = gt_x; r.mode = 0u; break;
            case MCOND_GE: r.mn = ge_m; r.xo = ge_x; r.mode = 0u; break;
            case MCOND_LT: r.mn = gt_m; r.xo = gt_x; r.swap_ab = true; r.mode = 0u; break;
            case MCOND_LE: r.mn = ge_m; r.xo = ge_x; r.swap_ab = true; r.mode = 0u; break;
            default: break;
        }
    } else {
        switch ((unsigned)cc) {
            case MCOND_NE: r.mn = eq_m; r.xo = eq_x; r.mode = 1u; break;
            case MCOND_LT: r.mn = ge_m; r.xo = ge_x; r.mode = 1u; break;
            case MCOND_LE: r.mn = gt_m; r.xo = gt_x; r.mode = 1u; break;
            case MCOND_GT: r.mn = ge_m; r.xo = ge_x; r.swap_ab = true; r.mode = 1u; break;
            case MCOND_GE: r.mn = gt_m; r.xo = gt_x; r.swap_ab = true; r.mode = 1u; break;
            default: break;
        }
    }
    return r;
}

typedef enum {
    PPC64_VCVT_NONE = 0u,
    PPC64_VCVT_VX_UNARY,  /* vx(d, 0, s, xo) */
    PPC64_VCVT_VX_ZEXT,   /* vxor 0,0,0; vx(d, 0, s, xo) */
    PPC64_VCVT_VX_TRUNC,  /* vx(d, s, s, xo) */
    PPC64_VCVT_XX2,       /* xx2(vd, vs, xo) */
    PPC64_VCVT_FPEXT,     /* xxmrghw/xxmrglw + xvcvspdp */
    PPC64_VCVT_FPTRUNC,   /* xvcvdpsp + xxsldwi + xxmrghw + xxpermdi */
} Ppc64VecCvtForm;

typedef struct {
    Ppc64VecCvtForm form;
    const char     *mn_le;
    const char     *mn_be;
    uint16_t        xo_le;
    uint16_t        xo_be;
} Ppc64VecCvtDesc;

static inline const Ppc64VecCvtDesc *ppc64_lookup_vec_cvt(PirVecCvtKind k) {
    static const Ppc64VecCvtDesc T[20] = {
        [PIR_VCVT_NONE]        = { PPC64_VCVT_NONE,     NULL,         NULL,         0u,    0u },
        [PIR_VCVT_SEXT_B2H]    = { PPC64_VCVT_VX_UNARY, "vupklsb",    "vupkhsb",  654u,  526u },
        [PIR_VCVT_SEXT_H2W]    = { PPC64_VCVT_VX_UNARY, "vupklsh",    "vupkhsh",  718u,  590u },
        [PIR_VCVT_SEXT_W2D]    = { PPC64_VCVT_VX_UNARY, "vupklsw",    "vupkhsw", 1742u, 1614u },
        [PIR_VCVT_ZEXT_B2H]    = { PPC64_VCVT_VX_ZEXT,  "vmrglb",     "vmrghb",   268u,   12u },
        [PIR_VCVT_ZEXT_H2W]    = { PPC64_VCVT_VX_ZEXT,  "vmrglh",     "vmrghh",   332u,   76u },
        [PIR_VCVT_ZEXT_W2D]    = { PPC64_VCVT_VX_ZEXT,  "vmrglw",     "vmrghw",   396u,  140u },
        [PIR_VCVT_TRUNC_H2B]   = { PPC64_VCVT_VX_TRUNC, "vpkuhum",    "vpkuhum",   14u,   14u },
        [PIR_VCVT_TRUNC_W2H]   = { PPC64_VCVT_VX_TRUNC, "vpkuwum",    "vpkuwum",   78u,   78u },
        [PIR_VCVT_TRUNC_D2W]   = { PPC64_VCVT_VX_TRUNC, "vpkudum",    "vpkudum", 1102u, 1102u },
        [PIR_VCVT_SITOFP_W2S]  = { PPC64_VCVT_XX2,      "xvcvsxwsp",  "xvcvsxwsp", 184u, 184u },
        [PIR_VCVT_UITOFP_W2S]  = { PPC64_VCVT_XX2,      "xvcvuxwsp",  "xvcvuxwsp", 168u, 168u },
        [PIR_VCVT_SITOFP_D2D]  = { PPC64_VCVT_XX2,      "xvcvsxddp",  "xvcvsxddp", 504u, 504u },
        [PIR_VCVT_UITOFP_D2D]  = { PPC64_VCVT_XX2,      "xvcvuxddp",  "xvcvuxddp", 488u, 488u },
        [PIR_VCVT_FPTOSI_S2W]  = { PPC64_VCVT_XX2,      "xvcvspsxws", "xvcvspsxws", 152u, 152u },
        [PIR_VCVT_FPTOUI_S2W]  = { PPC64_VCVT_XX2,      "xvcvspuxws", "xvcvspuxws", 136u, 136u },
        [PIR_VCVT_FPTOSI_D2D]  = { PPC64_VCVT_XX2,      "xvcvdpsxds", "xvcvdpsxds", 472u, 472u },
        [PIR_VCVT_FPTOUI_D2D]  = { PPC64_VCVT_XX2,      "xvcvdpuxds", "xvcvdpuxds", 456u, 456u },
        [PIR_VCVT_FPEXT_S2D]   = { PPC64_VCVT_FPEXT,    "xxmrglw",    "xxmrghw",   50u,   18u },
        [PIR_VCVT_FPTRUNC_D2S] = { PPC64_VCVT_FPTRUNC,  NULL,         NULL,         0u,    0u },
    };
    unsigned idx = (unsigned)k;
    return (idx < 20u) ? &T[idx] : &T[0];
}

#endif /* PIR_BACKEND_PPC32_COMMON_H */

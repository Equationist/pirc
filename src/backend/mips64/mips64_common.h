/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_MIPS64_COMMON_H
#define PIR_BACKEND_MIPS64_COMMON_H

/*
 * Shared intra-backend MIPS32 (O32) & MIPS64 (N64) helpers (SSOT across frame, asm, encode):
 * branch relaxation word estimates, GP/FP register bitmasks (with O32 even/odd f64 pairs),
 * implicit scratch/HI-LO/SP clobbers, memory/barrier predicates, MSA helpers, and FBC plans.
 */

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

/* Conservative word threshold for relaxing 16-bit PC-relative branches to 26-bit jumps. */
#define MIPS_BRANCH_RELAX_WORDS 24000u

static inline uint32_t mips64_msa_arr_df(MVecArr arr) {
    switch (arr) {
        case MARR_8B:  case MARR_16B: case MARR_32B: case MARR_64B: return 0u;
        case MARR_4H:  case MARR_8H:  case MARR_16H: case MARR_32H: return 1u;
        case MARR_2S:  case MARR_4S:  case MARR_8S:  case MARR_16S: return 2u;
        case MARR_2D:  case MARR_4D:  case MARR_8D:                 return 3u;
        case MARR_NONE:                                             return 2u;
    }
    return 2u;
}

static inline bool mips64_msa_mi10_fits(int64_t disp, uint32_t df) {
    int64_t scale = (int64_t)1 << df;
    if ((disp & (scale - 1)) != 0) return false;
    int64_t scaled = disp / scale;
    return scaled >= -512 && scaled <= 511;
}

/* Unaligned 8-byte MIPS64r2 ldl/ldr & sdl/sdr access both `disp` and `disp + 7`. */
static inline bool mips64_unaligned_8b_disp_fits(int64_t disp) {
    return disp >= -32768 && disp <= 32760;
}

/* Single source of truth for Big-Endian vs Little-Endian ldl/ldr & sdl/sdr byte offsets.
 *   BE: MSB is at disp+0 (left), LSB is at disp+7 (right).
 *   LE: MSB is at disp+7 (left), LSB is at disp+0 (right). */
static inline void mips64_unaligned_8b_offsets(bool is_big_endian, int64_t disp,
                                               int64_t *out_l_off, int64_t *out_r_off) {
    if (is_big_endian) {
        *out_l_off = disp;
        *out_r_off = disp + 7;
    } else {
        *out_l_off = disp + 7;
        *out_r_off = disp;
    }
}

static inline uint64_t mips_preg_bits(MPReg p, uint8_t width, bool is_64) {
    if (mips_is_fp_preg(p)) {
        uint32_t f = mips_reg_num(p) & 31u;
        uint64_t m = UINT64_C(1) << (32u + f);
        if (!is_64 && width == 8u && f + 1u < 32u) {
            m |= UINT64_C(1) << (32u + f + 1u);
        }
        return m;
    }
    uint32_t r = mips_reg_num(p) & 31u;
    return (r == 0u) ? 0u : (UINT64_C(1) << r);
}

static inline uint32_t mips_max_inst_words(const MInst *ins, bool is_64) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return is_64 ? 36u : 32u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return is_64 ? 30u : 28u;
    if (ins->op == MI_RV32_SWITCH_TBL) return is_64 ? 28u : 16u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return is_64 ? 18u : 16u;
    if (is_64) {
        if (ins->op == MI_VEC_SHUFFLE) return 18u;
        if (ins->op == MI_VEC_LD || ins->op == MI_VEC_ST) return 14u;
        if (ins->op == MI_RV32_LI || ins->op == MI_RV32_LOAD_IMM_F64) return 8u;
        if (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
            ins->op == MI_RV32_CALL ||
            ins->op == MI_RV32_SYM_ADDR || ins->op == MI_RV32_TLS_ADDR ||
            (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY)) {
            return 6u;
        }
        if (ins->op == MI_RV32_FEQ || ins->op == MI_RV32_FLT || ins->op == MI_RV32_FLE) return 4u;
    } else {
        if (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
            ins->op == MI_RV32_CALL ||
            ins->op == MI_RV32_LI || ins->op == MI_RV32_SYM_ADDR ||
            ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_LOAD_IMM_F64) {
            return 6u;
        }
    }
    return 3u;
}

static inline void mips_inst_rw_masks(const MInst *ins, bool is_64,
                                      uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (!is_64) {
                if (ins->op == MI_RV32_FCVT_S_D) {
                    w = (k == 0u) ? 4u : 8u;
                } else if (ins->op == MI_RV32_FCVT_D_S) {
                    w = (k == 0u) ? 8u : 4u;
                } else if (ins->op == MI_RV32_LOAD_IMM_F64) {
                    w = 8u;
                } else if (ins->op == MI_RV32_FMV_W_X || ins->op == MI_RV32_FMV_X_W) {
                    w = 4u;
                }
            }
            uint64_t bits = mips_preg_bits(ins->ops[k].u.preg, w, is_64);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    switch ((unsigned)ins->op) {
        case MI_RV32_MOV_SP:
            if (ins->aux_id == 0u) rd |= (UINT64_C(1) << 29u);
            else                   wr |= (UINT64_C(1) << 29u);
            break;
        case MI_RV32_RET:
            rd |= (UINT64_C(1) << 31u); /* $ra */
            break;
        case MI_T2_SELECT: case MI_RV32_BCC: case MI_T2_BCI:
        case MI_RV32_FEQ:  case MI_RV32_FLT: case MI_RV32_FLE:
        case MI_RV32_TLS_ADDR:
            wr |= (UINT64_C(1) << 1u); /* $1 ($at) */
            break;
        case MI_RV32_LOAD_IMM_F64:
            if (!is_64 || ins->ops[1].u.imm != 0) wr |= (UINT64_C(1) << 1u);
            break;
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_W_F:
            wr |= is_64 ? (UINT64_C(1) << (32u + 23u)) : (UINT64_C(3) << (32u + 18u));
            break;
        case MI_RV32_FCVT_F_WU:
            if (is_64) {
                wr |= (UINT64_C(1) << (32u + 23u)) | (UINT64_C(1) << 1u);
                if (ins->aux_width == 8u) wr |= (UINT64_C(1) << 24u);
            } else {
                wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(1) << 1u);
            }
            break;
        case MI_RV32_FCVT_WU_F:
            if (is_64) {
                wr |= (UINT64_C(1) << (32u + 23u));
                if (ins->aux_width == 8u) wr |= (UINT64_C(1) << (32u + 22u)) | (UINT64_C(1) << 1u);
            } else {
                wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(3) << (32u + 16u)) | (UINT64_C(1) << 1u);
            }
            break;
        case MI_RV32_SWITCH_TBL:
            wr |= (UINT64_C(1) << 1u) | (UINT64_C(1) << 24u) | (UINT64_C(1) << 25u);
            break;
        case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
            wr |= (UINT64_C(1) << 1u) | (UINT64_C(1) << 14u) | (UINT64_C(1) << 15u) |
                  (UINT64_C(1) << 24u) | (UINT64_C(1) << 25u);
            break;
        case MI_RV32_CALL: case MI_RV32_CALL_IND:
            wr |= (UINT64_C(1) << 1u) | (UINT64_C(1) << 25u) | (UINT64_C(1) << 31u);
            break;
        default:
            if (is_64 && ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) {
                wr |= (UINT64_C(1) << 1u) | (UINT64_C(1) << 24u) | (UINT64_C(1) << (32u + 23u));
            }
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static inline bool mips_is_mem_op(const MInst *ins, bool is_64) {
    switch ((unsigned)ins->op) {
        case MI_RV32_LD:           case MI_RV32_ST:
        case MI_RV32_FLD:          case MI_RV32_FST:
            return true;
        case MI_VEC_LD:            case MI_VEC_ST:
            return is_64;
        case MI_RV32_ATOMIC_RMW:   case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FENCE:        case MI_RV32_LOAD_IMM_F64:
        case MI_RV32_FCVT_F_WU:    case MI_RV32_FCVT_WU_F:
            return !is_64;
        default:
            return false;
    }
}

static inline bool mips_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_RV32_J:
        case MI_RV32_BCC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_RV32_RET:
        case MI_RV32_UNIMP:
        case MI_RV32_CALL:
        case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL:
        case MI_RV32_FENCE:
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
        case MI_RV32_MOV_SP:
        case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_WU_F:
        case MI_RV32_DIV:
        case MI_RV32_DIVU:
        case MI_RV32_REM:
        case MI_RV32_REMU:
        case MI_RV32_MULH:
        case MI_RV32_MULHU:
        case MI_T2_MUL_WIDE:
        case MI_RV32_TLS_ADDR:
            return true;
        default:
            return false;
    }
}

typedef enum {
    MIPS_FCMP_EQ = 0,  /* c.eq  (fn 0x32) */
    MIPS_FCMP_UEQ,     /* c.ueq (fn 0x33) */
    MIPS_FCMP_OLT,     /* c.olt (fn 0x34) */
    MIPS_FCMP_OLE      /* c.ole (fn 0x36) */
} MipsFcmpOp;

typedef struct {
    MipsFcmpOp op;
    bool       swap;
    bool       on_true;
} MipsFbcPlan;

static inline MipsFbcPlan mips_plan_fbc(MCond mc, bool unord) {
    MipsFbcPlan p = { MIPS_FCMP_EQ, false, true };
    if (mc == MCOND_EQ) {
        p.op = unord ? MIPS_FCMP_UEQ : MIPS_FCMP_EQ;
        p.on_true = true;
    } else if (mc == MCOND_NE) {
        p.op = unord ? MIPS_FCMP_EQ : MIPS_FCMP_UEQ;
        p.on_true = false;
    } else if (mc == MCOND_LT) {
        if (unord) { p.op = MIPS_FCMP_OLE; p.swap = true;  p.on_true = false; }
        else       { p.op = MIPS_FCMP_OLT; p.swap = false; p.on_true = true;  }
    } else if (mc == MCOND_LE) {
        if (unord) { p.op = MIPS_FCMP_OLT; p.swap = true;  p.on_true = false; }
        else       { p.op = MIPS_FCMP_OLE; p.swap = false; p.on_true = true;  }
    } else if (mc == MCOND_GT) {
        if (unord) { p.op = MIPS_FCMP_OLE; p.swap = false; p.on_true = false; }
        else       { p.op = MIPS_FCMP_OLT; p.swap = true;  p.on_true = true;  }
    } else { /* MCOND_GE */
        if (unord) { p.op = MIPS_FCMP_OLT; p.swap = false; p.on_true = false; }
        else       { p.op = MIPS_FCMP_OLE; p.swap = true;  p.on_true = true;  }
    }
    return p;
}

typedef enum {
    MIPS64_VFCMP_CEQ = 0, /* fceq  (sub4=2, fn=0x1A) */
    MIPS64_VFCMP_CUEQ,    /* fcueq (sub4=3, fn=0x1A) */
    MIPS64_VFCMP_CNE,     /* fcne  (sub4=3, fn=0x1C) */
    MIPS64_VFCMP_CUNE,    /* fcune (sub4=2, fn=0x1C) */
    MIPS64_VFCMP_CLT,     /* fclt  (sub4=4, fn=0x1A) */
    MIPS64_VFCMP_CULT,    /* fcult (sub4=5, fn=0x1A) */
    MIPS64_VFCMP_CLE,     /* fcle  (sub4=6, fn=0x1A) */
    MIPS64_VFCMP_CULE     /* fcule (sub4=7, fn=0x1A) */
} Mips64VecFcmpOp;

typedef struct {
    Mips64VecFcmpOp op;
    bool            swap;
} Mips64VecFcmpPlan;

static inline Mips64VecFcmpPlan mips64_plan_vec_fcmp(MCond mc, bool unord) {
    Mips64VecFcmpPlan p = { MIPS64_VFCMP_CEQ, false };
    switch ((unsigned)mc) {
        case MCOND_EQ: p.op = unord ? MIPS64_VFCMP_CUEQ : MIPS64_VFCMP_CEQ;  break;
        case MCOND_NE: p.op = unord ? MIPS64_VFCMP_CUNE : MIPS64_VFCMP_CNE;  break;
        case MCOND_LT: p.op = unord ? MIPS64_VFCMP_CULT : MIPS64_VFCMP_CLT;  break;
        case MCOND_LE: p.op = unord ? MIPS64_VFCMP_CULE : MIPS64_VFCMP_CLE;  break;
        case MCOND_GT: p.op = unord ? MIPS64_VFCMP_CULT : MIPS64_VFCMP_CLT;  p.swap = true; break;
        case MCOND_GE: p.op = unord ? MIPS64_VFCMP_CULE : MIPS64_VFCMP_CLE;  p.swap = true; break;
        default: break;
    }
    return p;
}

#endif /* PIR_BACKEND_MIPS64_COMMON_H */

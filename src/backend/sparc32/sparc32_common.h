/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PIR_SPARC32_COMMON_H
#define PIR_SPARC32_COMMON_H

/*
 * Shared intra-backend SPARCv8 32-bit helpers (SSOT across frame, asm, and encode):
 * register read/write bitmasks, memory-op and scheduling/delay-slot barrier predicates,
 * single-instruction delay-slot eligibility, and indexed-load pair matching.
 */

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

static inline bool sparc32_fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static inline uint64_t sparc32_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static inline void sparc32_inst_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u) {
                w = (ins->width == 8u) ? 4u : 8u;
            } else if (ins->op == MI_T2_FCVT_F2I && k == 1u) {
                w = ins->aux_width ? ins->aux_width : 8u;
            } else if ((ins->op == MI_T2_VMOV_G2D || ins->op == MI_T2_VMOV_D2G) &&
                       ins->ops[k].u.preg >= 32u) {
                w = 8u;
            }
            uint64_t bits = sparc32_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    /* Track implicit %g1..%g4 / %f26..%f31 / %sp / %fp / %o7 / %i7 usage across macros. */
    switch ((unsigned)ins->op) {
        case MI_T2_DIV:        case MI_T2_MUL_WIDE:   case MI_T2_ATOMIC_RMW:
        case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL: case MI_T2_LOAD_IMM_FP:
        case MI_T2_PUSH:       case MI_T2_SYM_ADDR:   case MI_T2_CMP_SELECT:
        case MI_T2_CMPI_SET:   case MI_T2_BCI:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_ADJ_SP:
            rd |= (UINT64_C(1) << SPARC_SP);
            wr |= (UINT64_C(1) << SPARC_SP) | (UINT64_C(0xF) << 1u);
            break;
        case MI_VA_START:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            /* Uses [%fp-8] and clobbers %g1..%g4 and regalloc scratch FP pairs %f26..%f31. */
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(0x3F) << 58u);
            break;
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SUB:  case MI_T2_MUL:
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                !sparc32_fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm)) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            bool bad_disp  = (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                              (!sparc32_fits_simm13(ins->ops[2].u.imm) ||
                               ((ins->op == MI_T2_VLD || ins->op == MI_T2_VST) &&
                                ins->width == 8u &&
                                !sparc32_fits_simm13(ins->ops[2].u.imm + 4))));
            if (unaligned || bad_disp) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        }
        case MI_T2_CALL: case MI_T2_CALL_IND:
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(1) << SPARC_O7);
            break;
        case MI_T2_RET:
            rd |= (UINT64_C(1) << SPARC_I7) | (UINT64_C(1) << SPARC_FP_REG);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static inline bool sparc32_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_LOAD_IMM_FP:
        case MI_T2_DMB: case MI_VA_START:
            return true;
        default:
            return false;
    }
}

static inline bool sparc32_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B:          case MI_T2_BC:         case MI_T2_BCI:
        case MI_T2_FBC:        case MI_T2_BR_Z:       case MI_T2_BR_NZ:
        case MI_T2_CALL:       case MI_T2_CALL_IND:   case MI_T2_RET:
        case MI_T2_TRAP:       case MI_T2_PUSH:       case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:        case MI_VA_START:
        case MI_T2_ATOMIC_LD:  case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET:    case MI_T2_CMPI_SET:   case MI_T2_FCMP_SET:
        case MI_T2_SELECT:     case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV:        case MI_T2_MUL_WIDE:
        case MI_T2_FCVT_I2F:   case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

/* Returns true iff `ins` emits EXACTLY 1 SPARCv8 instruction and does NOT modify %icc or %g1..%g4. */
static inline bool sparc32_is_single_ds_insn(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_LI: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) return false;
            uint32_t u = (uint32_t)ins->ops[1].u.imm;
            int32_t sv = (int32_t)u;
            return (sv >= -4096 && sv <= 4095) || ((u & 0x3FFu) == 0u);
        }
        case MI_T2_ADD: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: case MI_T2_NEG:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            return true;
        case MI_T2_ADDI: {
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (imm == 0) {
                return ins->ops[0].u.preg != ins->ops[1].u.preg;
            }
            return sparc32_fits_simm13(imm);
        }
        case MI_T2_SUB:
        case MI_T2_MUL:
            if (ins->ops[2].kind == MOP_IMM) {
                return sparc32_fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
            }
            return true;
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
            return sparc32_fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
        case MI_T2_EXT:
            return (ins->width == 1u && !ins->is_signed);
        case MI_T2_LD:
        case MI_T2_ST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && sparc32_fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FCVT_F2F:
            return true;
        default:
            return false;
    }
}

static inline bool sparc32_is_idx_load_pair(const MInst *a, const MInst *ld) {
    if (a->op != MI_T2_ADD || ld->op != MI_T2_LD) return false;
    if (a->op_count < 3u || ld->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_PREG) return false;
    if (ld->ops[0].kind != MOP_PREG || ld->ops[1].kind != MOP_PREG || ld->ops[2].kind != MOP_IMM) return false;
    bool unaligned = (ld->aux_width > 0u && ld->aux_width < ld->width);
    if (unaligned || ld->ops[2].u.imm != 0) return false;
    MPReg tmp = a->ops[0].u.preg;
    if (tmp == SPARC_G0) return false;
    return ld->ops[0].u.preg == tmp && ld->ops[1].u.preg == tmp;
}

#endif /* PIR_SPARC32_COMMON_H */

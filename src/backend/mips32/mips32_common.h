/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PIR_MIPS32_COMMON_H
#define PIR_MIPS32_COMMON_H

/*
 * Shared intra-backend MIPS32 (MIPS32r2 O32) helpers (SSOT across frame, asm, and encode):
 * worst-case word estimates for branch relaxation, GP/FP register bitmasks (with even/odd
 * f64 pairs), implicit scratch/HI-LO/SP clobbers, memory-op and scheduling/delay-slot barriers.
 */

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t mips32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return 32u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return 28u;
    if (ins->op == MI_RV32_SWITCH_TBL) return 16u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return 16u;
    if (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
        ins->op == MI_RV32_CALL ||
        ins->op == MI_RV32_LI || ins->op == MI_RV32_SYM_ADDR ||
        ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_LOAD_IMM_F64) {
        return 6u;
    }
    return 3u;
}

static inline uint64_t mips32_preg_bits(MPReg p, uint8_t width) {
    if (mips_is_fp_preg(p)) {
        uint32_t f = mips_reg_num(p) & 31u;
        uint64_t m = UINT64_C(1) << (32u + f);
        if (width == 8u && f + 1u < 32u) {
            m |= UINT64_C(1) << (32u + f + 1u);
        }
        return m;
    }
    uint32_t r = mips_reg_num(p) & 31u;
    return (r == 0u) ? 0u : (UINT64_C(1) << r);
}

static inline void mips32_inst_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_RV32_FCVT_S_D) {
                w = (k == 0u) ? 4u : 8u;
            } else if (ins->op == MI_RV32_FCVT_D_S) {
                w = (k == 0u) ? 8u : 4u;
            } else if (ins->op == MI_RV32_LOAD_IMM_F64) {
                w = 8u;
            } else if (ins->op == MI_RV32_FMV_W_X || ins->op == MI_RV32_FMV_X_W) {
                w = 4u;
            }
            uint64_t bits = mips32_preg_bits(ins->ops[k].u.preg, w);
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
        case MI_RV32_LOAD_IMM_F64: case MI_RV32_TLS_ADDR:
            wr |= (UINT64_C(1) << 1u); /* $1 ($at) */
            break;
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_W_F:
            wr |= (UINT64_C(3) << (32u + 18u)); /* $f18/$f19 scratch pair */
            break;
        case MI_RV32_FCVT_F_WU:
            wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(1) << 1u);
            break;
        case MI_RV32_FCVT_WU_F:
            wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(3) << (32u + 16u)) | (UINT64_C(1) << 1u);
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
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static inline bool mips32_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_RV32_LD:           case MI_RV32_ST:
        case MI_RV32_FLD:          case MI_RV32_FST:
        case MI_RV32_ATOMIC_RMW:   case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FENCE:        case MI_RV32_LOAD_IMM_F64:
        case MI_RV32_FCVT_F_WU:    case MI_RV32_FCVT_WU_F:
            return true;
        default:
            return false;
    }
}

static inline bool mips32_is_barrier(const MInst *ins) {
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

#endif /* PIR_MIPS32_COMMON_H */

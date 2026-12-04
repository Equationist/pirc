/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Shared internal helpers for LoongArch64 assembly emitter and direct ELF64 encoder.
 * Single source of truth for LSX lane/condition mapping and conservative instruction
 * word-count estimation for branch relaxation.
 */

#ifndef PIR_BACKEND_LOONGARCH64_COMMON_H
#define PIR_BACKEND_LOONGARCH64_COMMON_H

#include "backend/isel_common.h"
#include "backend/mir.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LA64_BRANCH_RELAX_THRESHOLD 20000u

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
            return 12u;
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

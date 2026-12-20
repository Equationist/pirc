/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared IBM s390x (SystemZ z13) inline helpers for ISel, Frame, ASM, and ELF Encoder.
 */

#ifndef PIR_BACKEND_S390X_COMMON_H
#define PIR_BACKEND_S390X_COMMON_H

#include "backend/isel_common.h"
#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline bool s390_fits_s16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static inline bool s390_fits_s20(int64_t v) {
    return v >= -524288 && v <= 524287;
}

static inline bool s390_fits_s32(int64_t v) {
    return v >= -2147483648LL && v <= 2147483647LL;
}

/* Match a non-zero contiguous bitmask ((1<<len)-1)<<tz for single-inst risbgn dst, src, i3, i4, 0. */
static inline bool s390_risbgn_and_mask(uint64_t u, uint32_t *out_i3, uint32_t *out_i4) {
    if (u == 0u || u == UINT64_MAX) return false;
    uint32_t tz = 0u;
    uint64_t v = u;
    while ((v & 1u) == 0u) { v >>= 1u; tz++; }
    if (v != UINT64_MAX && (v & (v + 1u)) != 0u) return false;
    uint32_t len = 0u;
    while (v != 0u) { v >>= 1u; len++; }
    uint32_t hi = tz + len - 1u;
    *out_i3 = 63u - hi;
    *out_i4 = (63u - tz) | 128u; /* bit 0 = zero unselected bits */
    return true;
}

static inline uint32_t s390_arr_es(MVecArr arr) {
    switch (arr) {
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B: return 0u;
        case MARR_4H: case MARR_8H:  case MARR_16H: case MARR_32H: return 1u;
        case MARR_2S: case MARR_4S:  case MARR_8S:  case MARR_16S: return 2u;
        case MARR_2D: case MARR_4D:  case MARR_8D:                 return 3u;
        case MARR_NONE:                                            return 2u;
    }
    return 2u;
}

static inline uint64_t s390_bswap64(uint64_t x) {
    return ((x & UINT64_C(0x00000000000000FF)) << 56u)
         | ((x & UINT64_C(0x000000000000FF00)) << 40u)
         | ((x & UINT64_C(0x0000000000FF0000)) << 24u)
         | ((x & UINT64_C(0x00000000FF000000)) << 8u)
         | ((x & UINT64_C(0x000000FF00000000)) >> 8u)
         | ((x & UINT64_C(0x0000FF0000000000)) >> 24u)
         | ((x & UINT64_C(0x00FF000000000000)) >> 40u)
         | ((x & UINT64_C(0xFF00000000000000)) >> 56u);
}

static inline bool s390_cond_is_unsigned(MCond c) {
    return c == MCOND_CC || c == MCOND_LS || c == MCOND_HI || c == MCOND_CS;
}

static inline uint32_t s390_int_mask(MCond c) {
    /* SystemZ CC masks: EQ=8, LT=4, GT=2, UN/OVF=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u,  [MCOND_NE] = 7u,  [MCOND_LT] = 4u,  [MCOND_CC] = 4u,
        [MCOND_LE] = 12u, [MCOND_LS] = 12u, [MCOND_GT] = 2u,  [MCOND_HI] = 2u,
        [MCOND_GE] = 10u, [MCOND_CS] = 10u
    };
    return ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
}

static inline uint32_t s390_fp_mask(MCond c, uint32_t unord) {
    /* SystemZ BFP compare CC masks: EQ=8, LT=4, GT=2, UN=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u, [MCOND_NE] = 6u, [MCOND_LT] = 4u,
        [MCOND_LE] = 12u, [MCOND_GT] = 2u, [MCOND_GE] = 10u
    };
    uint32_t m = ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
    if (unord != 0u) m |= 1u;
    return m;
}

typedef struct {
    uint64_t lo_bits;
    uint64_t hi_bits;
    bool     lo_use_lt;
    uint64_t sat_min;
    uint64_t sat_max;
} S390FptoiBounds;

static inline S390FptoiBounds s390_fptoi_bounds(bool is_signed, uint8_t dst_w, bool src_is_f64) {
    PirFptoiBounds b = pir_isel_fptoi_bounds(is_signed, dst_w);
    S390FptoiBounds out;
    out.lo_bits   = b.lo_f64_bits;
    out.hi_bits   = b.hi_f64_bits;
    out.lo_use_lt = b.lo_use_lt;
    out.sat_min   = b.sat_min;
    out.sat_max   = b.sat_max;
    if (!src_is_f64) {
        double dlo = 0.0, dhi = 0.0;
        memcpy(&dlo, &b.lo_f64_bits, 8u);
        memcpy(&dhi, &b.hi_f64_bits, 8u);
        float flo = (float)dlo, fhi = (float)dhi;
        uint32_t u32_lo = 0u, u32_hi = 0u;
        memcpy(&u32_lo, &flo, 4u);
        memcpy(&u32_hi, &fhi, 4u);
        out.lo_bits = u32_lo;
        out.hi_bits = u32_hi;
        if (is_signed && dst_w == 4u) out.lo_use_lt = true;
    }
    return out;
}

static inline uint32_t s390_est_inst_bytes(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_VEC_FCMP:
        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV:
        case MI_VEC_FSQRT:
            return (ins->arr == MARR_4S || ins->arr == MARR_2S) ? 192u : 24u;
        case MI_VEC_FMA:
            return (ins->arr == MARR_4S || ins->arr == MARR_2S) ? 256u : 24u;
        case MI_T2_BITOP:
            return 64u;
        case MI_T2_FCVT_F2I:
            return 192u;
        case MI_T2_ADJ_SP:
            return 128u;
        case MI_VEC_CVT:
        case MI_VEC_SHUFFLE:
            return 96u;
        case MI_T2_PUSH:
        case MI_T2_DIV:
        case MI_VA_START:
            return 64u;
        case MI_T2_MUL:
            return (ins->aux_id == 1u || ins->aux_id == 2u) ? 64u : 24u;
        case MI_VEC_MUL:
            return (ins->arr == MARR_2D) ? 64u : 24u;
        case MI_T2_SYM_ADDR:
        case MI_T2_ATOMIC_RMW:
        case MI_T2_ATOMIC_CAS:
            return 48u;
        case MI_T2_CMPI_SET:
        case MI_T2_CMP_SELECT:
            return 32u;
        case MI_NOP:
            return 0u;
        default:
            return 24u;
    }
}

static inline uint64_t s390_est_func_bytes(const MFunc *mf, const bool *blk_skip) {
    uint64_t est = 0u;
    for (uint32_t bi = 0u; bi < mf->blocks.len; ++bi) {
        if (bi > 0u && blk_skip && blk_skip[bi]) continue;
        const MBlock *blk = &mf->blocks.data[bi];
        for (uint32_t ji = 0u; ji < blk->insts.len; ++ji) {
            est += (uint64_t)s390_est_inst_bytes(&blk->insts.data[ji]);
        }
    }
    return est;
}

#endif /* PIR_BACKEND_S390X_COMMON_H */

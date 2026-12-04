/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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

static inline uint32_t s390_arr_es(MVecArr arr) {
    switch (arr) {
        case MARR_8B: case MARR_16B: return 0u;
        case MARR_4H: case MARR_8H:  return 1u;
        case MARR_2S: case MARR_4S:  return 2u;
        case MARR_2D:                return 3u;
        case MARR_NONE:              return 2u;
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

#endif /* PIR_BACKEND_S390X_COMMON_H */

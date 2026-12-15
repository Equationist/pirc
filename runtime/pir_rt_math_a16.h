/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared freestanding 128-bit atomics (__pir_atomic_*_16) and IEEE-754 C99 math
 * helpers (floor, ceil, trunc, round, sqrt, fma + float variants) for bare-metal
 * PIR runtimes (RV32, AVR, etc.).
 *
 * Define PIR_RT_SOFT_FLOAT before including on soft-float targets where PIR
 * lowers f32->i32 and f64->i64 (e.g. AVR, where C double is 32-bit).
 */

#ifndef PIR_RT_MATH_A16_H
#define PIR_RT_MATH_A16_H

static inline uint64_t pir_ieee_trunc64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    if (exp < 0) return u & UINT64_C(0x8000000000000000);
    if (exp >= 52) return u;
    uint64_t mask = (UINT64_C(1) << (52 - exp)) - 1u;
    return u & ~mask;
}

static inline uint64_t pir_ieee_floor64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < 0) {
        if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return u;
        return sign ? UINT64_C(0xBFF0000000000000) : UINT64_C(0);
    }
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint64_t t = u & ~mask;
    return sign ? (t + unit) : t;
}

static inline uint64_t pir_ieee_ceil64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < 0) {
        if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return u;
        return sign ? UINT64_C(0x8000000000000000) : UINT64_C(0x3FF0000000000000);
    }
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint64_t t = u & ~mask;
    return sign ? t : (t + unit);
}

static inline uint64_t pir_ieee_round64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < -1) return sign << 63u;
    if (exp == -1) return (sign << 63u) | UINT64_C(0x3FF0000000000000);
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t half = unit >> 1u;
    uint64_t mask = unit - 1u;
    uint64_t t = u & ~mask;
    return ((u & mask) >= half) ? (t + unit) : t;
}

static inline uint32_t pir_ieee_trunc32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    if (exp < 0) return u & UINT32_C(0x80000000);
    if (exp >= 23) return u;
    uint32_t mask = (UINT32_C(1) << (23 - exp)) - 1u;
    return u & ~mask;
}

static inline uint32_t pir_ieee_floor32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < 0) {
        if ((u & UINT32_C(0x7FFFFFFF)) == 0u) return u;
        return sign ? UINT32_C(0xBF800000) : UINT32_C(0);
    }
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint32_t t = u & ~mask;
    return sign ? (t + unit) : t;
}

static inline uint32_t pir_ieee_ceil32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < 0) {
        if ((u & UINT32_C(0x7FFFFFFF)) == 0u) return u;
        return sign ? UINT32_C(0x80000000) : UINT32_C(0x3F800000);
    }
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint32_t t = u & ~mask;
    return sign ? t : (t + unit);
}

static inline uint32_t pir_ieee_round32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < -1) return sign << 31u;
    if (exp == -1) return (sign << 31u) | UINT32_C(0x3F800000);
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t half = unit >> 1u;
    uint32_t mask = unit - 1u;
    uint32_t t = u & ~mask;
    return ((u & mask) >= half) ? (t + unit) : t;
}

/* 32x32 -> 64 unsigned multiply without triggering TI MSP430 __mspabi_mpyll (r8..r11 ABI). */
static inline uint64_t pir_mul32_64(uint32_t x, uint32_t y) {
#if defined(__MSP430__)
    uint32_t xl = x & UINT32_C(0xFFFF), xh = x >> 16u;
    uint32_t yl = y & UINT32_C(0xFFFF), yh = y >> 16u;
    uint32_t p00 = xl * yl;
    uint32_t p01 = xl * yh;
    uint32_t p10 = xh * yl;
    uint32_t p11 = xh * yh;
    uint32_t mid = (p00 >> 16u) + (p01 & UINT32_C(0xFFFF)) + (p10 & UINT32_C(0xFFFF));
    uint32_t lo = (p00 & UINT32_C(0xFFFF)) | (mid << 16u);
    uint32_t hi = p11 + (p01 >> 16u) + (p10 >> 16u) + (mid >> 16u);
    return ((uint64_t)hi << 32u) | (uint64_t)lo;
#else
    return (uint64_t)x * (uint64_t)y;
#endif
}

/* Exact single-rounding IEEE-754 RNE fmaf(a, b, c) using 64-bit integer arithmetic. */
static inline uint32_t pir_ieee_fma32(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t sa = a >> 31u, sb = b >> 31u, sc = c >> 31u;
    uint32_t sp = sa ^ sb;
    int ea = (int)((a >> 23u) & 0xFFu);
    int eb = (int)((b >> 23u) & 0xFFu);
    int ec = (int)((c >> 23u) & 0xFFu);
    uint32_t ma = a & UINT32_C(0x7FFFFF);
    uint32_t mb = b & UINT32_C(0x7FFFFF);
    uint32_t mc = c & UINT32_C(0x7FFFFF);
    const uint32_t qnan = UINT32_C(0x7FC00000);

    if ((ea == 255 && ma != 0u) || (eb == 255 && mb != 0u) || (ec == 255 && mc != 0u))
        return qnan;
    int a_zero = (ea == 0 && ma == 0u);
    int b_zero = (eb == 0 && mb == 0u);
    int c_zero = (ec == 0 && mc == 0u);
    if ((ea == 255 && b_zero) || (eb == 255 && a_zero)) return qnan;
    if (ea == 255 || eb == 255) {
        if (ec == 255 && sp != sc) return qnan;
        return (sp << 31u) | UINT32_C(0x7F800000);
    }
    if (ec == 255) return c;
    if (a_zero || b_zero) {
        if (c_zero) return (sp & sc) << 31u;
        return c;
    }

    if (ea == 0) { ea = 1; while ((ma & (UINT32_C(1) << 23u)) == 0u) { ma <<= 1u; ea--; } }
    else { ma |= (UINT32_C(1) << 23u); }
    if (eb == 0) { eb = 1; while ((mb & (UINT32_C(1) << 23u)) == 0u) { mb <<= 1u; eb--; } }
    else { mb |= (UINT32_C(1) << 23u); }

    /* Exact 48-bit product aligned to MSB at bit 61 (value = p * 2^(ep - 61)). */
    uint64_t pm = pir_mul32_64(ma, mb);
    int ep = (ea - 127) + (eb - 127);
    if ((pm & (UINT64_C(1) << 47u)) != 0u) { ep++; pm <<= 14u; }
    else { pm <<= 15u; }

    uint64_t cm = 0u;
    int ec_unb = ep;
    if (!c_zero) {
        if (ec == 0) { ec = 1; while ((mc & (UINT32_C(1) << 23u)) == 0u) { mc <<= 1u; ec--; } }
        else { mc |= (UINT32_C(1) << 23u); }
        ec_unb = ec - 127;
        cm = (uint64_t)mc << 38u;
    }

    int er;
    uint64_t r;
    uint32_t sr;
    if (c_zero) {
        er = ep; r = pm; sr = sp;
    } else {
        uint64_t p_al = pm, c_al = cm;
        if (ep >= ec_unb) {
            er = ep;
            int diff = ep - ec_unb;
            if (diff >= 63) c_al = 1u;
            else if (diff > 0) c_al = (c_al >> (unsigned)diff) |
                                      ((c_al & ((UINT64_C(1) << (unsigned)diff) - 1u)) != 0u ? 1u : 0u);
        } else {
            er = ec_unb;
            int diff = ec_unb - ep;
            if (diff >= 63) p_al = 1u;
            else p_al = (p_al >> (unsigned)diff) |
                        ((p_al & ((UINT64_C(1) << (unsigned)diff) - 1u)) != 0u ? 1u : 0u);
        }
        if (sp == sc) {
            r = p_al + c_al;
            sr = sp;
        } else if (p_al == c_al) {
            return 0u; /* Exact cancellation yields +0.0 in RNE */
        } else if (p_al > c_al) {
            r = p_al - c_al;
            sr = sp;
        } else {
            r = c_al - p_al;
            sr = sc;
        }
    }

    if ((r & (UINT64_C(1) << 62u)) != 0u) {
        r = (r >> 1u) | (r & 1u);
        er++;
    } else {
        while ((r & (UINT64_C(1) << 61u)) == 0u) { r <<= 1u; er--; }
    }

    int exp_biased = er + 127;
    if (exp_biased <= 0) {
        int sh = 1 - exp_biased;
        if (sh >= 63) r = 1u;
        else r = (r >> (unsigned)sh) | ((r & ((UINT64_C(1) << (unsigned)sh) - 1u)) != 0u ? 1u : 0u);
        exp_biased = 0;
    }
    uint32_t sig = (uint32_t)(r >> 38u);
    uint64_t rem = r & ((UINT64_C(1) << 38u) - 1u);
    uint64_t half = UINT64_C(1) << 37u;
    if (rem > half || (rem == half && (sig & 1u) != 0u)) {
        sig++;
        if (exp_biased == 0) {
            if (sig == (UINT32_C(1) << 23u)) { exp_biased = 1; sig = 0u; }
        } else if (sig == (UINT32_C(1) << 24u)) {
            sig >>= 1u;
            exp_biased++;
        }
    }
    if (exp_biased >= 255) return (sr << 31u) | UINT32_C(0x7F800000);
    return (sr << 31u) | ((uint32_t)exp_biased << 23u) | (sig & UINT32_C(0x7FFFFF));
}

/* 192-bit right shift with sticky bit folded into bit 0 of w[0]. */
static inline void pir_shr192_sticky(uint64_t w[3], int sh) {
    if (sh <= 0) return;
    if (sh >= 191) {
        uint64_t nz = (w[0] | w[1] | w[2]) != 0u ? 1u : 0u;
        w[2] = 0u; w[1] = 0u; w[0] = nz;
        return;
    }
    uint64_t sticky = 0u;
    while (sh >= 64) {
        sticky |= (w[0] != 0u);
        w[0] = w[1]; w[1] = w[2]; w[2] = 0u;
        sh -= 64;
    }
    if (sh > 0) {
        unsigned s = (unsigned)sh;
        unsigned rs = 64u - s;
        sticky |= ((w[0] & ((UINT64_C(1) << s) - 1u)) != 0u);
        w[0] = (w[0] >> s) | (w[1] << rs);
        w[1] = (w[1] >> s) | (w[2] << rs);
        w[2] = (w[2] >> s);
    }
    w[0] |= sticky;
}

/* Exact single-rounding IEEE-754 RNE fma(a, b, c) using portable 64-bit integer arithmetic. */
static inline uint64_t pir_ieee_fma64(uint64_t a, uint64_t b, uint64_t c) {
    uint64_t sa = a >> 63u, sb = b >> 63u, sc = c >> 63u;
    uint64_t sp = sa ^ sb;
    int ea = (int)((a >> 52u) & 0x7FFu);
    int eb = (int)((b >> 52u) & 0x7FFu);
    int ec = (int)((c >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0xFFFFFFFFFFFFF);
    uint64_t mb = b & UINT64_C(0xFFFFFFFFFFFFF);
    uint64_t mc = c & UINT64_C(0xFFFFFFFFFFFFF);
    const uint64_t qnan = UINT64_C(0x7FF8000000000000);
    const uint64_t inf  = UINT64_C(0x7FF0000000000000);

    if ((ea == 2047 && ma != 0u) || (eb == 2047 && mb != 0u) || (ec == 2047 && mc != 0u))
        return qnan;
    int a_zero = (ea == 0 && ma == 0u);
    int b_zero = (eb == 0 && mb == 0u);
    int c_zero = (ec == 0 && mc == 0u);
    if ((ea == 2047 && b_zero) || (eb == 2047 && a_zero)) return qnan;
    if (ea == 2047 || eb == 2047) {
        if (ec == 2047 && sp != sc) return qnan;
        return (sp << 63u) | inf;
    }
    if (ec == 2047) return c;
    if (a_zero || b_zero) {
        if (c_zero) return (sp & sc) << 63u;
        return c;
    }

    if (ea == 0) { ea = 1; while ((ma & (UINT64_C(1) << 52u)) == 0u) { ma <<= 1u; ea--; } }
    else { ma |= (UINT64_C(1) << 52u); }
    if (eb == 0) { eb = 1; while ((mb & (UINT64_C(1) << 52u)) == 0u) { mb <<= 1u; eb--; } }
    else { mb |= (UINT64_C(1) << 52u); }

    /* Exact 53x53 -> 106-bit product via 32x32->64 splits (no __int128 needed). */
    uint32_t a0 = (uint32_t)(ma & UINT64_C(0xFFFFFFFF)), a1 = (uint32_t)(ma >> 32u);
    uint32_t b0 = (uint32_t)(mb & UINT64_C(0xFFFFFFFF)), b1 = (uint32_t)(mb >> 32u);
    uint64_t p00 = pir_mul32_64(a0, b0);
    uint64_t p01 = pir_mul32_64(a0, b1);
    uint64_t p10 = pir_mul32_64(a1, b0);
    uint64_t p11 = pir_mul32_64(a1, b1);
    uint64_t mid = (p00 >> 32u) + (p01 & UINT64_C(0xFFFFFFFF)) + (p10 & UINT64_C(0xFFFFFFFF));
    uint64_t plo = (p00 & UINT64_C(0xFFFFFFFF)) | (mid << 32u);
    uint64_t phi = p11 + (p01 >> 32u) + (p10 >> 32u) + (mid >> 32u);

    /* Normalize 106-bit product into 192-bit p[3] with MSB at bit 189 (bit 61 of p[2]). */
    int ep = (ea - 1023) + (eb - 1023);
    uint64_t p[3];
    if ((phi & (UINT64_C(1) << 41u)) != 0u) {
        ep++;
        p[2] = (phi << 20u) | (plo >> 44u);
        p[1] = (plo << 20u);
        p[0] = 0u;
    } else {
        p[2] = (phi << 21u) | (plo >> 43u);
        p[1] = (plo << 21u);
        p[0] = 0u;
    }

    uint64_t cv[3] = {0u, 0u, 0u};
    int ec_unb = ep;
    if (!c_zero) {
        if (ec == 0) { ec = 1; while ((mc & (UINT64_C(1) << 52u)) == 0u) { mc <<= 1u; ec--; } }
        else { mc |= (UINT64_C(1) << 52u); }
        ec_unb = ec - 1023;
        cv[2] = mc << 9u;
    }

    int er;
    uint64_t r[3];
    uint64_t sr;
    if (c_zero) {
        er = ep; r[0] = p[0]; r[1] = p[1]; r[2] = p[2]; sr = sp;
    } else {
        if (ep >= ec_unb) {
            er = ep;
            pir_shr192_sticky(cv, ep - ec_unb);
        } else {
            er = ec_unb;
            pir_shr192_sticky(p, ec_unb - ep);
        }
        if (sp == sc) {
            r[0] = p[0] + cv[0];
            uint64_t c0 = (r[0] < p[0]) ? 1u : 0u;
            uint64_t s1 = p[1] + cv[1];
            uint64_t c1 = (s1 < p[1]) ? 1u : 0u;
            r[1] = s1 + c0;
            if (r[1] < s1) c1 = 1u;
            r[2] = p[2] + cv[2] + c1;
            sr = sp;
        } else {
            int cmp = 0;
            if (p[2] != cv[2]) cmp = (p[2] > cv[2]) ? 1 : -1;
            else if (p[1] != cv[1]) cmp = (p[1] > cv[1]) ? 1 : -1;
            else if (p[0] != cv[0]) cmp = (p[0] > cv[0]) ? 1 : -1;
            if (cmp == 0) return 0u; /* Exact cancellation yields +0.0 in RNE */
            const uint64_t *hi_w = (cmp > 0) ? p : cv;
            const uint64_t *lo_w = (cmp > 0) ? cv : p;
            sr = (cmp > 0) ? sp : sc;
            r[0] = hi_w[0] - lo_w[0];
            uint64_t b0_ = (hi_w[0] < lo_w[0]) ? 1u : 0u;
            uint64_t d1 = hi_w[1] - lo_w[1];
            uint64_t b1_ = (hi_w[1] < lo_w[1]) ? 1u : 0u;
            r[1] = d1 - b0_;
            if (d1 < b0_) b1_ = 1u;
            r[2] = hi_w[2] - lo_w[2] - b1_;
        }
    }

    while (r[2] == 0u) { r[2] = r[1]; r[1] = r[0]; r[0] = 0u; er -= 64; }
    while ((r[2] >> 62u) != 0u) {
        pir_shr192_sticky(r, 1);
        er++;
    }
    while ((r[2] & (UINT64_C(1) << 61u)) == 0u) {
        r[2] = (r[2] << 1u) | (r[1] >> 63u);
        r[1] = (r[1] << 1u) | (r[0] >> 63u);
        r[0] <<= 1u;
        er--;
    }

    int exp_biased = er + 1023;
    if (exp_biased <= 0) {
        pir_shr192_sticky(r, 1 - exp_biased);
        exp_biased = 0;
    }
    uint64_t sig = r[2] >> 9u;
    uint64_t guard = (r[2] >> 8u) & 1u;
    uint64_t sticky = ((r[2] & UINT64_C(0xFF)) | r[1] | r[0]) != 0u ? 1u : 0u;
    if (guard && (sticky || (sig & 1u))) {
        sig++;
        if (exp_biased == 0) {
            if (sig == (UINT64_C(1) << 52u)) { exp_biased = 1; sig = 0u; }
        } else if (sig == (UINT64_C(1) << 53u)) {
            sig >>= 1u;
            exp_biased++;
        }
    }
    if (exp_biased >= 2047) return (sr << 63u) | inf;
    return (sr << 63u) | ((uint64_t)exp_biased << 52u) | (sig & UINT64_C(0xFFFFFFFFFFFFF));
}

static inline uint32_t pir_ieee_sqrt32(uint32_t u) {
    uint32_t au = u & UINT32_C(0x7FFFFFFF);
    if (au == 0u) return u;
    if (au > UINT32_C(0x7F800000) || (u >> 31u) != 0u) return UINT32_C(0x7FC00000);
    if (au == UINT32_C(0x7F800000)) return u;
    int exp = (int)(u >> 23u);
    uint32_t sig = u & UINT32_C(0x007FFFFF);
    if (exp == 0) {
        exp = 1;
        while ((sig & (UINT32_C(1) << 23u)) == 0u) { sig <<= 1u; exp--; }
    } else {
        sig |= (UINT32_C(1) << 23u);
    }
    uint32_t bsum = (uint32_t)(exp + 127);
    if ((bsum & 1u) != 0u) sig <<= 1u;
    uint32_t out_exp = bsum >> 1u;
    uint32_t rem = sig << 1u;
    uint32_t q = 0u, s = 0u;
    for (uint32_t r = UINT32_C(1) << 24u; r != 0u; r >>= 1u) {
        uint32_t t = s + r;
        if (t <= rem) {
            rem -= t;
            q += r;
            s = t + r;
        }
        rem <<= 1u;
    }
    uint32_t mant = q >> 1u;
    if ((q & 1u) != 0u && (rem != 0u || (mant & 1u) != 0u)) {
        mant++;
        if (mant == (UINT32_C(1) << 24u)) {
            mant >>= 1u;
            out_exp++;
        }
    }
    return (out_exp << 23u) | (mant & UINT32_C(0x007FFFFF));
}

static inline uint64_t pir_ieee_sqrt64(uint64_t u) {
    uint64_t au = u & UINT64_C(0x7FFFFFFFFFFFFFFF);
    if (au == 0u) return u;
    if (au > UINT64_C(0x7FF0000000000000) || (u >> 63u) != 0u) return UINT64_C(0x7FF8000000000000);
    if (au == UINT64_C(0x7FF0000000000000)) return u;
    int exp = (int)(u >> 52u);
    uint64_t sig = u & UINT64_C(0x000FFFFFFFFFFFFF);
    if (exp == 0) {
        exp = 1;
        while ((sig & (UINT64_C(1) << 52u)) == 0u) { sig <<= 1u; exp--; }
    } else {
        sig |= (UINT64_C(1) << 52u);
    }
    uint32_t bsum = (uint32_t)(exp + 1023);
    if ((bsum & 1u) != 0u) sig <<= 1u;
    uint32_t out_exp = bsum >> 1u;
    uint64_t rem = sig << 1u;
    uint64_t q = 0u, s = 0u;
    for (uint64_t r = UINT64_C(1) << 53u; r != 0u; r >>= 1u) {
        uint64_t t = s + r;
        if (t <= rem) {
            rem -= t;
            q += r;
            s = t + r;
        }
        rem <<= 1u;
    }
    uint64_t mant = q >> 1u;
    if ((q & 1u) != 0u && (rem != 0u || (mant & 1u) != 0u)) {
        mant++;
        if (mant == (UINT64_C(1) << 53u)) {
            mant >>= 1u;
            out_exp++;
        }
    }
    return ((uint64_t)out_exp << 52u) | (mant & UINT64_C(0x000FFFFFFFFFFFFF));
}

#ifdef PIR_RT_SOFT_FLOAT

/* Soft-float ABI: PIR lowers f64->i64 and f32->i32, so libm symbols take/return u64/u32. */
uint64_t trunc(uint64_t x);
uint64_t floor(uint64_t x);
uint64_t ceil(uint64_t x);
uint64_t round(uint64_t x);
#ifndef PIR_RT_HAS_SQRT
uint64_t sqrt(uint64_t x);
#endif
uint64_t fma(uint64_t a, uint64_t b, uint64_t c);
uint32_t truncf(uint32_t x);
uint32_t floorf(uint32_t x);
uint32_t ceilf(uint32_t x);
uint32_t roundf(uint32_t x);
#ifndef PIR_RT_HAS_SQRT
uint32_t sqrtf(uint32_t x);
#endif
uint32_t fmaf(uint32_t a, uint32_t b, uint32_t c);

uint64_t trunc(uint64_t x) { return pir_ieee_trunc64(x); }
uint64_t floor(uint64_t x) { return pir_ieee_floor64(x); }
uint64_t ceil(uint64_t x)  { return pir_ieee_ceil64(x); }
uint64_t round(uint64_t x) { return pir_ieee_round64(x); }

#ifndef PIR_RT_HAS_SQRT
uint64_t sqrt(uint64_t u) { return pir_ieee_sqrt64(u); }
#endif

uint64_t fma(uint64_t a, uint64_t b, uint64_t c) {
    return pir_ieee_fma64(a, b, c);
}

uint32_t truncf(uint32_t x) { return pir_ieee_trunc32(x); }
uint32_t floorf(uint32_t x) { return pir_ieee_floor32(x); }
uint32_t ceilf(uint32_t x)  { return pir_ieee_ceil32(x); }
uint32_t roundf(uint32_t x) { return pir_ieee_round32(x); }
#ifndef PIR_RT_HAS_SQRT
uint32_t sqrtf(uint32_t x)  { return pir_ieee_sqrt32(x); }
#endif
uint32_t fmaf(uint32_t a, uint32_t b, uint32_t c) {
    return pir_ieee_fma32(a, b, c);
}

#else

static inline uint64_t pir_rt_f64_to_u64(double x) {
    uint64_t u;
    memcpy(&u, &x, 8u);
    return u;
}

static inline double pir_rt_u64_to_f64(uint64_t u) {
    double x;
    memcpy(&x, &u, 8u);
    return x;
}

static inline uint32_t pir_rt_f32_to_u32(float x) {
    uint32_t u;
    memcpy(&u, &x, 4u);
    return u;
}

static inline float pir_rt_u32_to_f32(uint32_t u) {
    float x;
    memcpy(&x, &u, 4u);
    return x;
}

double trunc(double x);
double floor(double x);
double ceil(double x);
double round(double x);
#ifndef PIR_RT_HAS_SQRT
double sqrt(double x);
#endif
double fma(double a, double b, double c);
float  truncf(float x);
float  floorf(float x);
float  ceilf(float x);
float  roundf(float x);
#ifndef PIR_RT_HAS_SQRT
float  sqrtf(float x);
#endif
float  fmaf(float a, float b, float c);

double trunc(double x) { return pir_rt_u64_to_f64(pir_ieee_trunc64(pir_rt_f64_to_u64(x))); }
double floor(double x) { return pir_rt_u64_to_f64(pir_ieee_floor64(pir_rt_f64_to_u64(x))); }
double ceil(double x)  { return pir_rt_u64_to_f64(pir_ieee_ceil64(pir_rt_f64_to_u64(x))); }
double round(double x) { return pir_rt_u64_to_f64(pir_ieee_round64(pir_rt_f64_to_u64(x))); }

#ifndef PIR_RT_HAS_SQRT
double sqrt(double x) { return pir_rt_u64_to_f64(pir_ieee_sqrt64(pir_rt_f64_to_u64(x))); }
#endif

double fma(double a, double b, double c) {
    return pir_rt_u64_to_f64(pir_ieee_fma64(pir_rt_f64_to_u64(a), pir_rt_f64_to_u64(b), pir_rt_f64_to_u64(c)));
}

float truncf(float x) { return pir_rt_u32_to_f32(pir_ieee_trunc32(pir_rt_f32_to_u32(x))); }
float floorf(float x) { return pir_rt_u32_to_f32(pir_ieee_floor32(pir_rt_f32_to_u32(x))); }
float ceilf(float x)  { return pir_rt_u32_to_f32(pir_ieee_ceil32(pir_rt_f32_to_u32(x))); }
float roundf(float x) { return pir_rt_u32_to_f32(pir_ieee_round32(pir_rt_f32_to_u32(x))); }
#ifndef PIR_RT_HAS_SQRT
float sqrtf(float x)  { return pir_rt_u32_to_f32(pir_ieee_sqrt32(pir_rt_f32_to_u32(x))); }
#endif
float fmaf(float a, float b, float c) {
    return pir_rt_u32_to_f32(pir_ieee_fma32(pir_rt_f32_to_u32(a), pir_rt_f32_to_u32(b), pir_rt_f32_to_u32(c)));
}

#endif /* PIR_RT_SOFT_FLOAT */

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order);
void __pir_atomic_store_16(void *ptr, const void *val, int32_t order);
void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order);
uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord);

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order) {
    (void)order;
    memcpy(out, ptr, 16u);
}

void __pir_atomic_store_16(void *ptr, const void *val, int32_t order) {
    (void)order;
    memcpy(ptr, val, 16u);
}

void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order) {
    (void)order;
    uint64_t o[2], v[2], n[2];
    memcpy(o, ptr, 16u);
    memcpy(v, val, 16u);
    memcpy(out, o, 16u);
    n[0] = o[0]; n[1] = o[1];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    if (op == 0)      { n[1] = o[1] + v[1]; n[0] = o[0] + v[0] + (n[1] < o[1] ? 1u : 0u); }
    else if (op == 1) { n[1] = o[1] - v[1]; n[0] = o[0] - v[0] - (o[1] < v[1] ? 1u : 0u); }
#else
    if (op == 0)      { n[0] = o[0] + v[0]; n[1] = o[1] + v[1] + (n[0] < o[0] ? 1u : 0u); }
    else if (op == 1) { n[0] = o[0] - v[0]; n[1] = o[1] - v[1] - (o[0] < v[0] ? 1u : 0u); }
#endif
    else if (op == 2) { n[0] = o[0] & v[0]; n[1] = o[1] & v[1]; }
    else if (op == 3) { n[0] = o[0] | v[0]; n[1] = o[1] | v[1]; }
    else if (op == 4) { n[0] = o[0] ^ v[0]; n[1] = o[1] ^ v[1]; }
    else if (op == 5) { n[0] = v[0];        n[1] = v[1];        }
    memcpy(ptr, n, 16u);
}

uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord) {
    (void)succ_ord; (void)fail_ord;
    uint8_t cur[16];
    memcpy(cur, ptr, 16u);
    memcpy(out, cur, 16u);
    uint8_t ok = (memcmp(cur, exp, 16u) == 0) ? 1u : 0u;
    if (ok) memcpy(ptr, des, 16u);
    return ok;
}

#endif /* PIR_RT_MATH_A16_H */

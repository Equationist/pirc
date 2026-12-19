/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Zero-dependency C99 cycle-accurate in-order RISC-V simulator supporting
 * RV32EC, RV32IMAFD, and RV64IMAFD (RV64GC) bare-metal ELF binaries.
 *
 * Pipeline model: classic 5-stage in-order RISC-V core (SiFive E21 / U54 / Rocket)
 * with per-register ready-cycle scoreboard, load-use hazard stalls, pipelined
 * multiplier, iterative integer/FP dividers, and branch/jump redirection penalties.
 *
 * Usage:
 *   rv_cycle_sim [--cycles] [--max-steps N] [--arch=auto|rv32ec|rv32|rv64] <binary.elf>
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Constants & Architecture Modes                                             */
/* -------------------------------------------------------------------------- */

#define RV_DEFAULT_RAM_SIZE   (16u * 1024u * 1024u)
#define RV_MAX_RAM_SIZE       (256u * 1024u * 1024u)
#define RV_DEFAULT_MAX_STEPS  UINT64_C(200000000)

#define MMIO_FINISHER_ADDR    UINT64_C(0x00100000)
#define MMIO_UART0_BASE       UINT64_C(0x10000000)
#define MMIO_UART0_END        UINT64_C(0x10000008)

#define F32_QNAN              UINT32_C(0x7FC00000)
#define F64_QNAN              UINT64_C(0x7FF8000000000000)

typedef enum {
    ARCH_AUTO = 0,
    ARCH_RV32EC,
    ARCH_RV32IMAC,
    ARCH_RV32IMAFC,
    ARCH_RV32,
    ARCH_RV64
} rv_arch_t;

typedef struct {
    rv_arch_t arch;
    bool is_rv64;
    bool is_rve;
    bool has_m;
    bool has_a;
    bool has_fd;
    bool has_d;

    uint64_t x[32];
    uint64_t f[32];
    uint64_t pc;

    /* CSRs */
    uint64_t mstatus;
    uint64_t mtvec;
    uint64_t mepc;
    uint64_t mcause;
    uint64_t mtval;
    uint64_t mscratch;
    uint64_t mie;
    uint64_t mip;
    uint32_t fcsr;

    /* LR/SC reservation */
    bool resv_valid;
    uint64_t resv_addr;

    /* Flat RAM */
    uint8_t *ram;
    uint64_t ram_base;
    uint64_t ram_size;

    /* In-order 5-stage pipeline scoreboard & counters */
    uint64_t gpr_ready[32];
    uint64_t fpr_ready[32];
    uint64_t div_ready;
    uint64_t fdiv_ready;
    uint64_t cycle;
    uint64_t insns;
    uint64_t stalls;
    uint64_t br_pen;
    uint64_t sp_init;
    uint64_t sp_min;

    /* Execution status */
    bool halted;
    int exit_code;
} rv_cpu_t;

/* -------------------------------------------------------------------------- */
/* Little-Endian Helpers & Sign Extension                                     */
/* -------------------------------------------------------------------------- */

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & UINT64_C(0xFFFFFFFF)));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static inline int64_t sext_bits(uint64_t val, unsigned bits) {
    uint64_t shift = 64u - bits;
    return (int64_t)(val << shift) >> shift;
}

static inline uint64_t mask_xlen(const rv_cpu_t *cpu, uint64_t v) {
    return cpu->is_rv64 ? v : (v & UINT64_C(0xFFFFFFFF));
}

static inline int64_t sext_xlen(const rv_cpu_t *cpu, uint64_t v) {
    return cpu->is_rv64 ? (int64_t)v : (int64_t)(int32_t)(uint32_t)v;
}

static inline void write_gpr(rv_cpu_t *cpu, uint32_t rd, uint64_t val) {
    if (rd != 0u) {
        cpu->x[rd] = mask_xlen(cpu, val);
    }
}

/* -------------------------------------------------------------------------- */
/* Pure C99 128-bit High Multiply Helpers (No __int128 Required)              */
/* -------------------------------------------------------------------------- */

static uint64_t mulhu64(uint64_t a, uint64_t b) {
    uint64_t a0 = a & UINT64_C(0xFFFFFFFF);
    uint64_t a1 = a >> 32;
    uint64_t b0 = b & UINT64_C(0xFFFFFFFF);
    uint64_t b1 = b >> 32;

    uint64_t p00 = a0 * b0;
    uint64_t p01 = a0 * b1;
    uint64_t p10 = a1 * b0;
    uint64_t p11 = a1 * b1;

    uint64_t mid = (p00 >> 32) + (p01 & UINT64_C(0xFFFFFFFF)) + (p10 & UINT64_C(0xFFFFFFFF));
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

static uint64_t mulh64(uint64_t a, uint64_t b) {
    uint64_t hi = mulhu64(a, b);
    if ((a >> 63) != 0u) {
        hi -= b;
    }
    if ((b >> 63) != 0u) {
        hi -= a;
    }
    return hi;
}

static uint64_t mulhsu64(uint64_t a, uint64_t b) {
    uint64_t hi = mulhu64(a, b);
    if ((a >> 63) != 0u) {
        hi -= b;
    }
    return hi;
}

/* -------------------------------------------------------------------------- */
/* Pure C99 IEEE-754 Single/Double Helpers (Zero libm Dependency)             */
/* -------------------------------------------------------------------------- */

static inline float u32_to_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline double u64_to_f64(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static inline uint64_t f64_to_u64(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static inline bool f32_is_nan(uint32_t u) {
    return (u & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000);
}

static inline bool f32_is_inf(uint32_t u) {
    return (u & UINT32_C(0x7FFFFFFF)) == UINT32_C(0x7F800000);
}

static inline bool f32_is_zero(uint32_t u) {
    return (u & UINT32_C(0x7FFFFFFF)) == 0u;
}

static inline bool f64_is_nan(uint64_t u) {
    return (u & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000);
}

static inline bool f64_is_inf(uint64_t u) {
    return (u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == UINT64_C(0x7FF0000000000000);
}

static inline bool f64_is_zero(uint64_t u) {
    return (u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u;
}

static inline uint32_t f32_canon(uint32_t u) {
    return f32_is_nan(u) ? F32_QNAN : u;
}

static inline uint64_t f64_canon(uint64_t u) {
    return f64_is_nan(u) ? F64_QNAN : u;
}

static inline uint32_t f32_unbox(uint64_t reg) {
    return ((reg >> 32) == UINT32_C(0xFFFFFFFF)) ? (uint32_t)reg : F32_QNAN;
}

static inline uint64_t f32_box(uint32_t u) {
    return UINT64_C(0xFFFFFFFF00000000) | (uint64_t)u;
}

/* Exact IEEE-754 RNE single-precision square root */
static uint32_t f32_sqrt_u32(uint32_t u) {
    if (f32_is_nan(u)) {
        return F32_QNAN;
    }
    if (f32_is_zero(u)) {
        return u; /* sqrt(-0.0) = -0.0, sqrt(+0.0) = +0.0 */
    }
    if ((u & UINT32_C(0x80000000)) != 0u) {
        return F32_QNAN;
    }
    if (f32_is_inf(u)) {
        return u;
    }

    int32_t e;
    uint32_t mant = u & UINT32_C(0x007FFFFF);
    uint32_t exp_bits = (u >> 23) & 0xFFu;
    if (exp_bits == 0u) {
        e = -126;
        while ((mant & UINT32_C(0x00800000)) == 0u) {
            mant <<= 1;
            e--;
        }
    } else {
        e = (int32_t)exp_bits - 127;
        mant |= UINT32_C(0x00800000);
    }

    if ((e & 1) != 0) {
        mant <<= 1;
        e--;
    }
    int32_t res_e = e / 2;

    /* 50-bit radicand = mant << 25; compute 25-bit root + exact remainder */
    uint64_t n = (uint64_t)mant << 25;
    uint64_t rem = 0;
    uint64_t q = 0;
    for (int k = 24; k >= 0; --k) {
        uint64_t bits = (n >> (2 * k)) & 3u;
        rem = (rem << 2) | bits;
        uint64_t trial = (q << 2) | 1u;
        q <<= 1;
        if (rem >= trial) {
            rem -= trial;
            q |= 1u;
        }
    }

    uint32_t sig = (uint32_t)(q >> 1);
    if ((q & 1u) != 0u && (rem != 0u || (sig & 1u) != 0u)) {
        sig++;
        if (sig == (UINT32_C(1) << 24)) {
            sig >>= 1;
            res_e++;
        }
    }

    uint32_t out_exp = (uint32_t)(res_e + 127);
    return (out_exp << 23) | (sig & UINT32_C(0x007FFFFF));
}

/* Exact IEEE-754 RNE double-precision square root */
static uint64_t f64_sqrt_u64(uint64_t u) {
    if (f64_is_nan(u)) {
        return F64_QNAN;
    }
    if (f64_is_zero(u)) {
        return u;
    }
    if ((u & UINT64_C(0x8000000000000000)) != 0u) {
        return F64_QNAN;
    }
    if (f64_is_inf(u)) {
        return u;
    }

    int32_t e;
    uint64_t mant = u & UINT64_C(0x000FFFFFFFFFFFFF);
    uint32_t exp_bits = (uint32_t)((u >> 52) & 0x7FFu);
    if (exp_bits == 0u) {
        e = -1022;
        while ((mant & (UINT64_C(1) << 52)) == 0u) {
            mant <<= 1;
            e--;
        }
    } else {
        e = (int32_t)exp_bits - 1023;
        mant |= (UINT64_C(1) << 52);
    }

    if ((e & 1) != 0) {
        mant <<= 1;
        e--;
    }
    int32_t res_e = e / 2;

    /* 108-bit radicand = mant << 54: top 54 bits are mant (pairs 53..27),
     * bottom 54 bits are 0 (pairs 26..0). Max rem/trial <= 2^56, fits in uint64_t. */
    uint64_t rem = 0;
    uint64_t q = 0;
    for (int k = 53; k >= 0; --k) {
        uint64_t bits = 0;
        if (k >= 27) {
            bits = (mant >> (2 * (k - 27))) & 3u;
        }
        rem = (rem << 2) | bits;
        uint64_t trial = (q << 2) | 1u;
        q <<= 1;
        if (rem >= trial) {
            rem -= trial;
            q |= 1u;
        }
    }

    uint64_t sig = q >> 1;
    if ((q & 1u) != 0u && (rem != 0u || (sig & 1u) != 0u)) {
        sig++;
        if (sig == (UINT64_C(1) << 53)) {
            sig >>= 1;
            res_e++;
        }
    }

    uint64_t out_exp = (uint64_t)(res_e + 1023);
    return (out_exp << 52) | (sig & UINT64_C(0x000FFFFFFFFFFFFF));
}

/* Exact IEEE-754 RNE single-precision FMA via double + Boldo-Melquiond round-to-odd */
static uint32_t f32_fma_u32(uint32_t ua, uint32_t ub, uint32_t uc) {
    if (f32_is_nan(ua) || f32_is_nan(ub) || f32_is_nan(uc)) {
        return F32_QNAN;
    }
    bool a_inf = f32_is_inf(ua), b_inf = f32_is_inf(ub), c_inf = f32_is_inf(uc);
    bool a_zero = f32_is_zero(ua), b_zero = f32_is_zero(ub);
    uint32_t p_sign = (ua ^ ub) & UINT32_C(0x80000000);
    if ((a_inf && b_zero) || (b_inf && a_zero)) {
        return F32_QNAN;
    }
    if (a_inf || b_inf) {
        if (c_inf && ((uc & UINT32_C(0x80000000)) != p_sign)) {
            return F32_QNAN;
        }
        return p_sign | UINT32_C(0x7F800000);
    }
    if (c_inf) {
        return uc;
    }

    double p = (double)u32_to_f32(ua) * (double)u32_to_f32(ub);
    double dc = (double)u32_to_f32(uc);
    double s = p + dc;
    if (s == 0.0) {
        return f32_to_u32((float)s);
    }
    double v = s - p;
    double err = (p - (s - v)) + (dc - v);
    if (err != 0.0) {
        uint64_t su = f64_to_u64(s);
        if ((su & 1u) == 0u) {
            if ((s > 0.0) == (err > 0.0)) {
                su += 1u;
            } else {
                su -= 1u;
            }
            s = u64_to_f64(su);
        }
    }
    return f32_canon(f32_to_u32((float)s));
}

/* Exact IEEE-754 RNE double-precision FMA using 128-bit integer arithmetic */
typedef struct {
    uint64_t hi;
    uint64_t lo;
} u128_t;

static inline u128_t u128_mul64(uint64_t a, uint64_t b) {
    u128_t r;
    r.lo = a * b;
    r.hi = mulhu64(a, b);
    return r;
}

static inline u128_t u128_add(u128_t a, u128_t b) {
    u128_t r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo ? 1u : 0u);
    return r;
}

static inline u128_t u128_sub(u128_t a, u128_t b) {
    u128_t r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - (a.lo < b.lo ? 1u : 0u);
    return r;
}

static inline int u128_cmp(u128_t a, u128_t b) {
    if (a.hi != b.hi) {
        return a.hi < b.hi ? -1 : 1;
    }
    if (a.lo != b.lo) {
        return a.lo < b.lo ? -1 : 1;
    }
    return 0;
}

static inline u128_t u128_shl(u128_t a, int s) {
    u128_t r;
    if (s <= 0) {
        return a;
    }
    if (s >= 128) {
        r.hi = 0;
        r.lo = 0;
        return r;
    }
    if (s >= 64) {
        r.hi = a.lo << (s - 64);
        r.lo = 0;
        return r;
    }
    r.hi = (a.hi << s) | (a.lo >> (64 - s));
    r.lo = a.lo << s;
    return r;
}

/* Shift right with sticky bit folded into LSB (bit 0) */
static u128_t u128_shr_sticky(u128_t a, int s) {
    u128_t r = {0, 0};
    if (s <= 0) {
        return a;
    }
    if (s >= 128) {
        r.lo = (a.hi != 0u || a.lo != 0u) ? 1u : 0u;
        return r;
    }
    uint64_t sticky = 0;
    if (s >= 64) {
        int rs = s - 64;
        sticky = (a.lo != 0u) ? 1u : 0u;
        if (rs > 0) {
            if ((a.hi & ((UINT64_C(1) << rs) - 1u)) != 0u) {
                sticky = 1u;
            }
            r.lo = a.hi >> rs;
        } else {
            r.lo = a.hi;
        }
        r.lo |= sticky;
        return r;
    }
    if ((a.lo & ((UINT64_C(1) << s) - 1u)) != 0u) {
        sticky = 1u;
    }
    r.lo = (a.lo >> s) | (a.hi << (64 - s)) | sticky;
    r.hi = a.hi >> s;
    return r;
}

static int clz64(uint64_t v) {
    int n = 0;
    if (v == 0u) {
        return 64;
    }
    if ((v & UINT64_C(0xFFFFFFFF00000000)) == 0u) { n += 32; v <<= 32; }
    if ((v & UINT64_C(0xFFFF000000000000)) == 0u) { n += 16; v <<= 16; }
    if ((v & UINT64_C(0xFF00000000000000)) == 0u) { n += 8;  v <<= 8;  }
    if ((v & UINT64_C(0xF000000000000000)) == 0u) { n += 4;  v <<= 4;  }
    if ((v & UINT64_C(0xC000000000000000)) == 0u) { n += 2;  v <<= 2;  }
    if ((v & UINT64_C(0x8000000000000000)) == 0u) { n += 1; }
    return n;
}

static uint64_t f64_unpack(uint64_t u, int *exp_out) {
    uint64_t mant = u & UINT64_C(0x000FFFFFFFFFFFFF);
    uint32_t eb = (uint32_t)((u >> 52) & 0x7FFu);
    if (eb == 0u) {
        int e = -1022;
        while ((mant & (UINT64_C(1) << 52)) == 0u) {
            mant <<= 1;
            e--;
        }
        *exp_out = e;
    } else {
        *exp_out = (int)eb - 1023;
        mant |= (UINT64_C(1) << 52);
    }
    return mant;
}

static uint64_t f64_fma_u64(uint64_t ua, uint64_t ub, uint64_t uc) {
    if (f64_is_nan(ua) || f64_is_nan(ub) || f64_is_nan(uc)) {
        return F64_QNAN;
    }
    bool a_inf = f64_is_inf(ua), b_inf = f64_is_inf(ub), c_inf = f64_is_inf(uc);
    bool a_zero = f64_is_zero(ua), b_zero = f64_is_zero(ub), c_zero = f64_is_zero(uc);
    uint64_t p_sign = (ua ^ ub) & UINT64_C(0x8000000000000000);
    if ((a_inf && b_zero) || (b_inf && a_zero)) {
        return F64_QNAN;
    }
    if (a_inf || b_inf) {
        if (c_inf && ((uc & UINT64_C(0x8000000000000000)) != p_sign)) {
            return F64_QNAN;
        }
        return p_sign | UINT64_C(0x7FF0000000000000);
    }
    if (c_inf) {
        return uc;
    }
    if (a_zero || b_zero) {
        if (c_zero) {
            /* +0 + -0 = +0; -0 + -0 = -0 */
            return (p_sign & uc) & UINT64_C(0x8000000000000000);
        }
        return uc;
    }
    if (c_zero) {
        return f64_canon(f64_to_u64(u64_to_f64(ua) * u64_to_f64(ub)));
    }

    int ea = 0, eb = 0, ec = 0;
    uint64_t ma = f64_unpack(ua, &ea);
    uint64_t mb = f64_unpack(ub, &eb);
    uint64_t mc = f64_unpack(uc, &ec);

    /* Product = (ma * mb) * 2^(ea + eb - 104); shift left by 20 so MSB is at bit 124 or 125 */
    u128_t pm = u128_mul64(ma, mb);
    int pe = ea + eb;
    /* Normalize pm so bit 125 is the leading 1 (leaving 2 guard bits at top for addition) */
    int p_lz = (pm.hi != 0u) ? clz64(pm.hi) : (64 + clz64(pm.lo));
    int p_msb = 127 - p_lz; /* 104 or 105 */
    if (p_msb == 105) {
        pe += 1;
    }
    pm = u128_shl(pm, 125 - p_msb);

    /* C = mc * 2^(ec - 52); shift left by 73 so leading 1 is at bit 125 */
    u128_t cm = {0, mc};
    cm = u128_shl(cm, 125 - 52);
    int ce = ec;

    uint64_t c_sign = uc & UINT64_C(0x8000000000000000);
    uint64_t r_sign;
    int re;
    u128_t rm;

    if (pe >= ce) {
        re = pe;
        cm = u128_shr_sticky(cm, pe - ce);
    } else {
        re = ce;
        pm = u128_shr_sticky(pm, ce - pe);
    }

    if (p_sign == c_sign) {
        r_sign = p_sign;
        rm = u128_add(pm, cm);
    } else {
        int cmp = u128_cmp(pm, cm);
        if (cmp == 0) {
            return 0u; /* exact cancellation -> +0.0 in RNE */
        } else if (cmp > 0) {
            r_sign = p_sign;
            rm = u128_sub(pm, cm);
        } else {
            r_sign = c_sign;
            rm = u128_sub(cm, pm);
        }
    }

    /* Normalize rm so leading 1 is at bit 55 (53 sig bits in [55:3], plus 3 GRS bits [2:0]) */
    int r_lz = (rm.hi != 0u) ? clz64(rm.hi) : (64 + clz64(rm.lo));
    int r_msb = 127 - r_lz;
    re += (r_msb - 125);

    if (re < -1022) {
        /* Subnormal or underflow */
        int sub_shift = -1022 - re;
        int total_shr = (r_msb - 55) + sub_shift;
        if (total_shr >= 0) {
            rm = u128_shr_sticky(rm, total_shr);
        } else {
            rm = u128_shl(rm, -total_shr);
        }
        uint64_t val = rm.lo;
        uint64_t sig = val >> 3;
        uint64_t grs = val & 7u;
        if (grs > 4u || (grs == 4u && (sig & 1u) != 0u)) {
            sig++;
        }
        if (sig >= (UINT64_C(1) << 52)) {
            return r_sign | (UINT64_C(1) << 52) | (sig & UINT64_C(0x000FFFFFFFFFFFFF));
        }
        return r_sign | sig;
    }

    int shr = r_msb - 55;
    if (shr > 0) {
        rm = u128_shr_sticky(rm, shr);
    } else if (shr < 0) {
        rm = u128_shl(rm, -shr);
    }
    uint64_t val = rm.lo;
    uint64_t sig = val >> 3;
    uint64_t grs = val & 7u;
    if (grs > 4u || (grs == 4u && (sig & 1u) != 0u)) {
        sig++;
        if (sig == (UINT64_C(1) << 53)) {
            sig >>= 1;
            re++;
        }
    }
    if (re > 1023) {
        return r_sign | UINT64_C(0x7FF0000000000000);
    }
    return r_sign | ((uint64_t)(re + 1023) << 52) | (sig & UINT64_C(0x000FFFFFFFFFFFFF));
}

static uint32_t f32_minmax(uint32_t ua, uint32_t ub, bool is_max) {
    bool an = f32_is_nan(ua);
    bool bn = f32_is_nan(ub);
    if (an && bn) {
        return F32_QNAN;
    }
    if (an) {
        return ub;
    }
    if (bn) {
        return ua;
    }
    if (f32_is_zero(ua) && f32_is_zero(ub)) {
        /* -0.0 < +0.0 */
        bool a_neg = (ua & UINT32_C(0x80000000)) != 0u;
        if (is_max) {
            return a_neg ? ub : ua;
        }
        return a_neg ? ua : ub;
    }
    float fa = u32_to_f32(ua);
    float fb = u32_to_f32(ub);
    if (is_max) {
        return (fa > fb) ? ua : ub;
    }
    return (fa < fb) ? ua : ub;
}

static uint64_t f64_minmax(uint64_t ua, uint64_t ub, bool is_max) {
    bool an = f64_is_nan(ua);
    bool bn = f64_is_nan(ub);
    if (an && bn) {
        return F64_QNAN;
    }
    if (an) {
        return ub;
    }
    if (bn) {
        return ua;
    }
    if (f64_is_zero(ua) && f64_is_zero(ub)) {
        bool a_neg = (ua & UINT64_C(0x8000000000000000)) != 0u;
        if (is_max) {
            return a_neg ? ub : ua;
        }
        return a_neg ? ua : ub;
    }
    double da = u64_to_f64(ua);
    double db = u64_to_f64(ub);
    if (is_max) {
        return (da > db) ? ua : ub;
    }
    return (da < db) ? ua : ub;
}

static uint64_t f32_classify(uint32_t u) {
    uint32_t sign = u >> 31;
    uint32_t eb = (u >> 23) & 0xFFu;
    uint32_t frac = u & UINT32_C(0x007FFFFF);
    if (eb == 0xFFu) {
        if (frac == 0u) {
            return sign ? (UINT64_C(1) << 0) : (UINT64_C(1) << 7);
        }
        return ((frac & UINT32_C(0x00400000)) != 0u) ? (UINT64_C(1) << 9) : (UINT64_C(1) << 8);
    }
    if (eb == 0u) {
        if (frac == 0u) {
            return sign ? (UINT64_C(1) << 3) : (UINT64_C(1) << 4);
        }
        return sign ? (UINT64_C(1) << 2) : (UINT64_C(1) << 5);
    }
    return sign ? (UINT64_C(1) << 1) : (UINT64_C(1) << 6);
}

static uint64_t f64_classify(uint64_t u) {
    uint64_t sign = u >> 63;
    uint64_t eb = (u >> 52) & 0x7FFu;
    uint64_t frac = u & UINT64_C(0x000FFFFFFFFFFFFF);
    if (eb == 0x7FFu) {
        if (frac == 0u) {
            return sign ? (UINT64_C(1) << 0) : (UINT64_C(1) << 7);
        }
        return ((frac & (UINT64_C(1) << 51)) != 0u) ? (UINT64_C(1) << 9) : (UINT64_C(1) << 8);
    }
    if (eb == 0u) {
        if (frac == 0u) {
            return sign ? (UINT64_C(1) << 3) : (UINT64_C(1) << 4);
        }
        return sign ? (UINT64_C(1) << 2) : (UINT64_C(1) << 5);
    }
    return sign ? (UINT64_C(1) << 1) : (UINT64_C(1) << 6);
}

/* UB-free IEEE-754 f64 -> signed/unsigned 32/64-bit integer conversion with RISC-V saturation */
static uint64_t fcvt_f64_to_int(uint64_t u, bool is_signed, bool is_64, uint32_t rm) {
    uint64_t max_pos;
    uint64_t min_neg;
    if (is_64) {
        max_pos = is_signed ? (uint64_t)INT64_MAX : UINT64_MAX;
        min_neg = is_signed ? (UINT64_C(1) << 63) : 0u;
    } else {
        max_pos = is_signed ? (uint64_t)INT32_MAX : (uint64_t)(int64_t)(int32_t)UINT32_MAX;
        min_neg = is_signed ? (uint64_t)(int64_t)INT32_MIN : 0u;
    }

    bool sign = (u >> 63) != 0u;
    uint32_t eb = (uint32_t)((u >> 52) & 0x7FFu);
    uint64_t frac = u & UINT64_C(0x000FFFFFFFFFFFFF);

    if (eb == 0x7FFu) {
        if (frac != 0u) {
            return max_pos; /* NaN -> max positive */
        }
        return sign ? min_neg : max_pos;
    }
    if (eb == 0u && frac == 0u) {
        return 0u;
    }

    int e = (eb == 0u) ? -1022 : ((int)eb - 1023);
    uint64_t sig = (eb == 0u) ? frac : (frac | (UINT64_C(1) << 52));

    if (e >= 64) {
        return sign ? min_neg : max_pos;
    }

    uint64_t mag = 0;
    bool round_bit = false;
    bool sticky_bit = false;
    int shift = e - 52;
    if (shift >= 0) {
        mag = sig << shift;
    } else {
        int rshift = -shift;
        if (rshift < 64) {
            mag = sig >> rshift;
            round_bit = ((sig >> (rshift - 1)) & 1u) != 0u;
            if (rshift > 1) {
                sticky_bit = (sig & ((UINT64_C(1) << (rshift - 1)) - 1u)) != 0u;
            }
        } else {
            mag = 0;
            round_bit = false;
            sticky_bit = (sig != 0u);
        }
    }

    bool inc = false;
    switch (rm) {
        case 0u: /* RNE */
            inc = round_bit && (sticky_bit || ((mag & 1u) != 0u));
            break;
        case 1u: /* RTZ */
            inc = false;
            break;
        case 2u: /* RDN */
            inc = sign && (round_bit || sticky_bit);
            break;
        case 3u: /* RUP */
            inc = !sign && (round_bit || sticky_bit);
            break;
        case 4u: /* RMM */
            inc = round_bit;
            break;
        default:
            inc = round_bit && (sticky_bit || ((mag & 1u) != 0u));
            break;
    }

    bool overflow = false;
    if (inc) {
        if (mag == UINT64_MAX) {
            overflow = true;
        } else {
            mag += 1u;
        }
    }

    if (!is_signed) {
        if (sign) {
            return 0u;
        }
        if (overflow || (!is_64 && mag > UINT32_MAX)) {
            return max_pos;
        }
        return is_64 ? mag : (uint64_t)(int64_t)(int32_t)(uint32_t)mag;
    } else {
        uint64_t lim_pos = is_64 ? (uint64_t)INT64_MAX : (uint64_t)INT32_MAX;
        uint64_t lim_neg = is_64 ? (UINT64_C(1) << 63) : (UINT64_C(1) << 31);
        if (!sign) {
            if (overflow || mag > lim_pos) {
                return max_pos;
            }
            return mag;
        } else {
            if (overflow || mag >= lim_neg) {
                return min_neg;
            }
            return UINT64_C(0) - mag;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Pipeline Scoreboard Helpers                                                */
/* -------------------------------------------------------------------------- */

static inline void stall_gpr(rv_cpu_t *cpu, uint32_t r) {
    if (r != 0u && cpu->gpr_ready[r] > cpu->cycle) {
        uint64_t delta = cpu->gpr_ready[r] - cpu->cycle;
        cpu->cycle += delta;
        cpu->stalls += delta;
    }
}

static inline void stall_fpr(rv_cpu_t *cpu, uint32_t r) {
    if (cpu->fpr_ready[r] > cpu->cycle) {
        uint64_t delta = cpu->fpr_ready[r] - cpu->cycle;
        cpu->cycle += delta;
        cpu->stalls += delta;
    }
}

static inline void stall_until(rv_cpu_t *cpu, uint64_t ready_cycle) {
    if (ready_cycle > cpu->cycle) {
        uint64_t delta = ready_cycle - cpu->cycle;
        cpu->cycle += delta;
        cpu->stalls += delta;
    }
}

static inline void set_gpr_ready(rv_cpu_t *cpu, uint32_t rd, uint64_t latency) {
    if (rd != 0u) {
        cpu->gpr_ready[rd] = cpu->cycle + latency;
    }
}

static inline void set_fpr_ready(rv_cpu_t *cpu, uint32_t rd, uint64_t latency) {
    cpu->fpr_ready[rd] = cpu->cycle + latency;
}

static inline void add_br_pen(rv_cpu_t *cpu, uint64_t pen) {
    cpu->cycle += pen;
    cpu->br_pen += pen;
}

/* -------------------------------------------------------------------------- */
/* Memory & MMIO Access                                                       */
/* -------------------------------------------------------------------------- */

static inline bool ram_check(const rv_cpu_t *cpu, uint64_t addr, uint64_t size) {
    return addr >= cpu->ram_base && size <= cpu->ram_size &&
           (addr - cpu->ram_base) <= (cpu->ram_size - size);
}

static bool mem_read(rv_cpu_t *cpu, uint64_t addr, uint32_t size, uint64_t *out) {
    addr = mask_xlen(cpu, addr);
    if (addr >= MMIO_UART0_BASE && addr < MMIO_UART0_END) {
        if (addr == MMIO_UART0_BASE + 5u) {
            *out = 0x60u; /* NS16550A LSR: TEMT | THRE (TX ready) */
        } else {
            *out = 0u;
        }
        return true;
    }
    if (addr == MMIO_FINISHER_ADDR) {
        *out = 0u;
        return true;
    }
    if (!ram_check(cpu, addr, size)) {
        return false;
    }
    const uint8_t *p = cpu->ram + (addr - cpu->ram_base);
    switch (size) {
        case 1u: *out = p[0]; return true;
        case 2u: *out = rd_le16(p); return true;
        case 4u: *out = rd_le32(p); return true;
        case 8u: *out = rd_le64(p); return true;
        default: return false;
    }
}

static bool mem_write(rv_cpu_t *cpu, uint64_t addr, uint32_t size, uint64_t val) {
    addr = mask_xlen(cpu, addr);
    if (addr == MMIO_FINISHER_ADDR) {
        uint32_t w = (uint32_t)val;
        uint32_t status = w & 0xFFFFu;
        if (status == 0x5555u || status == 0x7777u) {
            cpu->halted = true;
            cpu->exit_code = 0;
        } else if (status == 0x3333u) {
            cpu->halted = true;
            cpu->exit_code = (int)((w >> 16) & 0xFFu);
        } else {
            cpu->halted = true;
            cpu->exit_code = (int)(w & 0xFFu);
        }
        return true;
    }
    if (addr >= MMIO_UART0_BASE && addr < MMIO_UART0_END) {
        if (addr == MMIO_UART0_BASE) {
            int ch = (int)(val & 0xFFu);
            fputc(ch, stdout);
            if (ch == '\n') {
                fflush(stdout);
            }
        }
        return true;
    }
    if (!ram_check(cpu, addr, size)) {
        return false;
    }
    uint8_t *p = cpu->ram + (addr - cpu->ram_base);
    switch (size) {
        case 1u: p[0] = (uint8_t)(val & 0xFFu); return true;
        case 2u: wr_le16(p, (uint16_t)(val & 0xFFFFu)); return true;
        case 4u: wr_le32(p, (uint32_t)(val & UINT32_C(0xFFFFFFFF))); return true;
        case 8u: wr_le64(p, val); return true;
        default: return false;
    }
}

/* -------------------------------------------------------------------------- */
/* Trap & Semihosting Handling                                                */
/* -------------------------------------------------------------------------- */

static void take_trap(rv_cpu_t *cpu, uint64_t cause, uint64_t tval) {
    cpu->resv_valid = false;
    cpu->mepc = cpu->pc;
    cpu->mcause = cause;
    cpu->mtval = tval;
    uint64_t handler = mask_xlen(cpu, cpu->mtvec & ~UINT64_C(3));
    if (handler != 0u && handler != cpu->pc) {
        cpu->pc = handler;
        add_br_pen(cpu, 2u);
    } else {
        cpu->halted = true;
        cpu->exit_code = 132;
    }
}

static bool handle_semihosting(rv_cpu_t *cpu) {
    if (!ram_check(cpu, cpu->pc, 4u)) {
        return false;
    }
    if (cpu->pc < cpu->ram_base + 4u || !ram_check(cpu, cpu->pc - 4u, 12u)) {
        return false;
    }
    uint32_t prev_w = rd_le32(cpu->ram + (cpu->pc - 4u - cpu->ram_base));
    uint32_t next_w = rd_le32(cpu->ram + (cpu->pc + 4u - cpu->ram_base));
    if (prev_w != UINT32_C(0x01f01013) || next_w != UINT32_C(0x40705013)) {
        return false;
    }

    uint64_t op = cpu->x[10];  /* a0 */
    uint64_t arg = cpu->x[11]; /* a1 */

    if (op == 0x20u) {
        /* SYS_EXIT_EXTENDED: a1 -> {reason, subcode} (two XLEN words) */
        uint32_t wsz = cpu->is_rv64 ? 8u : 4u;
        uint64_t reason = 0, subcode = 0;
        if (mem_read(cpu, arg, wsz, &reason) && mem_read(cpu, arg + wsz, wsz, &subcode)) {
            (void)reason;
            cpu->exit_code = (int)(subcode & 0xFFu);
        } else {
            cpu->exit_code = 1;
        }
        cpu->halted = true;
        return true;
    }
    if (op == 0x18u) {
        /* SYS_EXIT */
        if (cpu->is_rv64 && ram_check(cpu, arg, 16u)) {
            uint64_t reason = 0, subcode = 0;
            mem_read(cpu, arg, 8u, &reason);
            mem_read(cpu, arg + 8u, 8u, &subcode);
            cpu->exit_code = (reason == 0x20026u) ? (int)(subcode & 0xFFu) : 1;
        } else {
            cpu->exit_code = (arg == 0x20026u) ? 0 : 1;
        }
        cpu->halted = true;
        return true;
    }
    if (op == 0x03u) {
        /* SYS_WRITEC: a1 points to single char */
        uint64_t ch = 0;
        if (mem_read(cpu, arg, 1u, &ch)) {
            fputc((int)(ch & 0xFFu), stdout);
            if (ch == '\n') {
                fflush(stdout);
            }
        }
        write_gpr(cpu, 10u, 0u);
        cpu->pc = mask_xlen(cpu, cpu->pc + 4u);
        return true;
    }
    if (op == 0x04u) {
        /* SYS_WRITE0: a1 points to NUL-terminated string */
        for (uint64_t i = 0; i < 65536u; ++i) {
            uint64_t ch = 0;
            if (!mem_read(cpu, arg + i, 1u, &ch) || ch == 0u) {
                break;
            }
            fputc((int)(ch & 0xFFu), stdout);
        }
        fflush(stdout);
        write_gpr(cpu, 10u, 0u);
        cpu->pc = mask_xlen(cpu, cpu->pc + 4u);
        return true;
    }

    write_gpr(cpu, 10u, ~UINT64_C(0));
    cpu->pc = mask_xlen(cpu, cpu->pc + 4u);
    return true;
}

/* -------------------------------------------------------------------------- */
/* 32-bit Instruction Encoders (for RVC Expansion)                            */
/* -------------------------------------------------------------------------- */

static inline uint32_t enc_r(uint32_t funct7, uint32_t rs2, uint32_t rs1,
                             uint32_t funct3, uint32_t rd, uint32_t opcode) {
    return (funct7 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

static inline uint32_t enc_i(int32_t imm, uint32_t rs1, uint32_t funct3,
                             uint32_t rd, uint32_t opcode) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

static inline uint32_t enc_s(int32_t imm, uint32_t rs2, uint32_t rs1,
                             uint32_t funct3, uint32_t opcode) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7Fu) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | ((u & 0x1Fu) << 7) | opcode;
}

static inline uint32_t enc_b(int32_t imm, uint32_t rs2, uint32_t rs1,
                             uint32_t funct3, uint32_t opcode) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 12) & 1u) << 31) |
           (((u >> 5) & 0x3Fu) << 25) |
           (rs2 << 20) |
           (rs1 << 15) |
           (funct3 << 12) |
           (((u >> 1) & 0xFu) << 8) |
           (((u >> 11) & 1u) << 7) |
           opcode;
}

static inline uint32_t enc_u(int32_t imm, uint32_t rd, uint32_t opcode) {
    return ((uint32_t)imm & UINT32_C(0xFFFFF000)) | (rd << 7) | opcode;
}

static inline uint32_t enc_j(int32_t imm, uint32_t rd, uint32_t opcode) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 20) & 1u) << 31) |
           (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) |
           (((u >> 12) & 0xFFu) << 12) |
           (rd << 7) |
           opcode;
}

/* -------------------------------------------------------------------------- */
/* 16-bit RVC Decompressor (RV32C / RV64C / RV32EC)                           */
/* -------------------------------------------------------------------------- */

static bool expand_rvc(const rv_cpu_t *cpu, uint16_t h, uint32_t *out_insn) {
    uint32_t op = h & 3u;
    uint32_t funct3 = ((uint32_t)h >> 13) & 7u;

    if (op == 0u) {
        /* Quadrant 0 */
        uint32_t rdp = 8u + (((uint32_t)h >> 2) & 7u);
        uint32_t rs1p = 8u + (((uint32_t)h >> 7) & 7u);
        switch (funct3) {
            case 0u: { /* C.ADDI4SPN */
                uint32_t nzuimm = (((uint32_t)h >> 7) & 0x30u)   /* [12:11] -> [5:4] */
                                | (((uint32_t)h >> 1) & 0x3C0u)  /* [10:7]  -> [9:6] */
                                | (((uint32_t)h >> 4) & 0x04u)   /* [6]     -> [2]   */
                                | (((uint32_t)h >> 2) & 0x08u);  /* [5]     -> [3]   */
                if (nzuimm == 0u) {
                    return false; /* c.unimp (0x0000) or illegal */
                }
                *out_insn = enc_i((int32_t)nzuimm, 2u, 0u, rdp, 0x13u);
                return true;
            }
            case 1u: { /* C.FLD */
                if (!cpu->has_d) {
                    return false;
                }
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)     /* [12:10] -> [5:3] */
                              | (((uint32_t)h << 1) & 0xC0u);    /* [6:5]   -> [7:6] */
                *out_insn = enc_i((int32_t)uimm, rs1p, 3u, rdp, 0x07u);
                return true;
            }
            case 2u: { /* C.LW */
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)     /* [12:10] -> [5:3] */
                              | (((uint32_t)h >> 4) & 0x04u)     /* [6]     -> [2]   */
                              | (((uint32_t)h << 1) & 0x40u);    /* [5]     -> [6]   */
                *out_insn = enc_i((int32_t)uimm, rs1p, 2u, rdp, 0x03u);
                return true;
            }
            case 3u: { /* RV32: C.FLW, RV64: C.LD */
                if (cpu->is_rv64) {
                    uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                                  | (((uint32_t)h << 1) & 0xC0u);
                    *out_insn = enc_i((int32_t)uimm, rs1p, 3u, rdp, 0x03u);
                    return true;
                }
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                              | (((uint32_t)h >> 4) & 0x04u)
                              | (((uint32_t)h << 1) & 0x40u);
                *out_insn = enc_i((int32_t)uimm, rs1p, 2u, rdp, 0x07u);
                return true;
            }
            case 5u: { /* C.FSD */
                if (!cpu->has_d) {
                    return false;
                }
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                              | (((uint32_t)h << 1) & 0xC0u);
                *out_insn = enc_s((int32_t)uimm, rdp, rs1p, 3u, 0x27u);
                return true;
            }
            case 6u: { /* C.SW */
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                              | (((uint32_t)h >> 4) & 0x04u)
                              | (((uint32_t)h << 1) & 0x40u);
                *out_insn = enc_s((int32_t)uimm, rdp, rs1p, 2u, 0x23u);
                return true;
            }
            case 7u: { /* RV32: C.FSW, RV64: C.SD */
                if (cpu->is_rv64) {
                    uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                                  | (((uint32_t)h << 1) & 0xC0u);
                    *out_insn = enc_s((int32_t)uimm, rdp, rs1p, 3u, 0x23u);
                    return true;
                }
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = (((uint32_t)h >> 7) & 0x38u)
                              | (((uint32_t)h >> 4) & 0x04u)
                              | (((uint32_t)h << 1) & 0x40u);
                *out_insn = enc_s((int32_t)uimm, rdp, rs1p, 2u, 0x27u);
                return true;
            }
            default:
                return false;
        }
    }

    if (op == 1u) {
        /* Quadrant 1 */
        uint32_t rd = ((uint32_t)h >> 7) & 31u;
        uint32_t imm6_u = ((((uint32_t)h >> 12) & 1u) << 5) | (((uint32_t)h >> 2) & 31u);
        int32_t imm6 = (int32_t)sext_bits(imm6_u, 6u);

        switch (funct3) {
            case 0u: /* C.NOP / C.ADDI */
                *out_insn = enc_i(imm6, rd, 0u, rd, 0x13u);
                return true;
            case 1u: { /* RV32: C.JAL, RV64: C.ADDIW */
                if (cpu->is_rv64) {
                    if (rd == 0u) {
                        return false;
                    }
                    *out_insn = enc_i(imm6, rd, 0u, rd, 0x1Bu);
                    return true;
                }
                uint32_t j_u = ((((uint32_t)h >> 12) & 1u) << 11)
                             | ((((uint32_t)h >> 11) & 1u) << 4)
                             | ((((uint32_t)h >> 9) & 3u) << 8)
                             | ((((uint32_t)h >> 8) & 1u) << 10)
                             | ((((uint32_t)h >> 7) & 1u) << 6)
                             | ((((uint32_t)h >> 6) & 1u) << 7)
                             | ((((uint32_t)h >> 3) & 7u) << 1)
                             | ((((uint32_t)h >> 2) & 1u) << 5);
                int32_t j_imm = (int32_t)sext_bits(j_u, 12u);
                *out_insn = enc_j(j_imm, 1u, 0x6Fu);
                return true;
            }
            case 2u: /* C.LI */
                *out_insn = enc_i(imm6, 0u, 0u, rd, 0x13u);
                return true;
            case 3u: { /* C.ADDI16SP (rd==2) / C.LUI */
                if (rd == 2u) {
                    uint32_t sp_u = ((((uint32_t)h >> 12) & 1u) << 9)
                                  | ((((uint32_t)h >> 6) & 1u) << 4)
                                  | ((((uint32_t)h >> 5) & 1u) << 6)
                                  | ((((uint32_t)h >> 3) & 3u) << 7)
                                  | ((((uint32_t)h >> 2) & 1u) << 5);
                    if (sp_u == 0u) {
                        return false;
                    }
                    int32_t sp_imm = (int32_t)sext_bits(sp_u, 10u);
                    *out_insn = enc_i(sp_imm, 2u, 0u, 2u, 0x13u);
                    return true;
                }
                if (imm6_u == 0u) {
                    return false;
                }
                int32_t lui_imm = (int32_t)((uint32_t)imm6 << 12);
                *out_insn = enc_u(lui_imm, rd, 0x37u);
                return true;
            }
            case 4u: { /* C.SRLI / C.SRAI / C.ANDI / C.SUB / C.XOR / C.OR / C.AND / C.SUBW / C.ADDW */
                uint32_t sub = ((uint32_t)h >> 10) & 3u;
                uint32_t rdp = 8u + (((uint32_t)h >> 7) & 7u);
                if (sub == 0u) { /* C.SRLI */
                    if (!cpu->is_rv64 && ((imm6_u & 0x20u) != 0u)) {
                        return false;
                    }
                    *out_insn = enc_i((int32_t)imm6_u, rdp, 5u, rdp, 0x13u);
                    return true;
                }
                if (sub == 1u) { /* C.SRAI */
                    if (!cpu->is_rv64 && ((imm6_u & 0x20u) != 0u)) {
                        return false;
                    }
                    *out_insn = enc_i((int32_t)(0x400u | imm6_u), rdp, 5u, rdp, 0x13u);
                    return true;
                }
                if (sub == 2u) { /* C.ANDI */
                    *out_insn = enc_i(imm6, rdp, 7u, rdp, 0x13u);
                    return true;
                }
                uint32_t rs2p = 8u + (((uint32_t)h >> 2) & 7u);
                uint32_t op2 = ((((uint32_t)h >> 12) & 1u) << 2) | (((uint32_t)h >> 5) & 3u);
                switch (op2) {
                    case 0u: *out_insn = enc_r(0x20u, rs2p, rdp, 0u, rdp, 0x33u); return true; /* SUB */
                    case 1u: *out_insn = enc_r(0x00u, rs2p, rdp, 4u, rdp, 0x33u); return true; /* XOR */
                    case 2u: *out_insn = enc_r(0x00u, rs2p, rdp, 6u, rdp, 0x33u); return true; /* OR  */
                    case 3u: *out_insn = enc_r(0x00u, rs2p, rdp, 7u, rdp, 0x33u); return true; /* AND */
                    case 4u:
                        if (!cpu->is_rv64) return false;
                        *out_insn = enc_r(0x20u, rs2p, rdp, 0u, rdp, 0x3Bu); /* SUBW */
                        return true;
                    case 5u:
                        if (!cpu->is_rv64) return false;
                        *out_insn = enc_r(0x00u, rs2p, rdp, 0u, rdp, 0x3Bu); /* ADDW */
                        return true;
                    default:
                        return false;
                }
            }
            case 5u: { /* C.J */
                uint32_t j_u = ((((uint32_t)h >> 12) & 1u) << 11)
                             | ((((uint32_t)h >> 11) & 1u) << 4)
                             | ((((uint32_t)h >> 9) & 3u) << 8)
                             | ((((uint32_t)h >> 8) & 1u) << 10)
                             | ((((uint32_t)h >> 7) & 1u) << 6)
                             | ((((uint32_t)h >> 6) & 1u) << 7)
                             | ((((uint32_t)h >> 3) & 7u) << 1)
                             | ((((uint32_t)h >> 2) & 1u) << 5);
                int32_t j_imm = (int32_t)sext_bits(j_u, 12u);
                *out_insn = enc_j(j_imm, 0u, 0x6Fu);
                return true;
            }
            case 6u:
            case 7u: { /* C.BEQZ / C.BNEZ */
                uint32_t rs1p = 8u + (((uint32_t)h >> 7) & 7u);
                uint32_t b_u = ((((uint32_t)h >> 12) & 1u) << 8)
                             | ((((uint32_t)h >> 10) & 3u) << 3)
                             | ((((uint32_t)h >> 5) & 3u) << 6)
                             | ((((uint32_t)h >> 3) & 3u) << 1)
                             | ((((uint32_t)h >> 2) & 1u) << 5);
                int32_t b_imm = (int32_t)sext_bits(b_u, 9u);
                *out_insn = enc_b(b_imm, 0u, rs1p, (funct3 == 6u) ? 0u : 1u, 0x63u);
                return true;
            }
            default:
                return false;
        }
    }

    if (op == 2u) {
        /* Quadrant 2 */
        uint32_t rd = ((uint32_t)h >> 7) & 31u;
        uint32_t rs2 = ((uint32_t)h >> 2) & 31u;
        uint32_t shamt = ((((uint32_t)h >> 12) & 1u) << 5) | rs2;

        switch (funct3) {
            case 0u: { /* C.SLLI */
                if (!cpu->is_rv64 && ((shamt & 0x20u) != 0u)) {
                    return false;
                }
                *out_insn = enc_i((int32_t)shamt, rd, 1u, rd, 0x13u);
                return true;
            }
            case 1u: { /* C.FLDSP */
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = ((((uint32_t)h >> 12) & 1u) << 5)
                              | ((((uint32_t)h >> 5) & 3u) << 3)
                              | ((((uint32_t)h >> 2) & 7u) << 6);
                *out_insn = enc_i((int32_t)uimm, 2u, 3u, rd, 0x07u);
                return true;
            }
            case 2u: { /* C.LWSP */
                if (rd == 0u) {
                    return false;
                }
                uint32_t uimm = ((((uint32_t)h >> 12) & 1u) << 5)
                              | ((((uint32_t)h >> 4) & 7u) << 2)
                              | ((((uint32_t)h >> 2) & 3u) << 6);
                *out_insn = enc_i((int32_t)uimm, 2u, 2u, rd, 0x03u);
                return true;
            }
            case 3u: { /* RV32: C.FLWSP, RV64: C.LDSP */
                if (cpu->is_rv64) {
                    if (rd == 0u) {
                        return false;
                    }
                    uint32_t uimm = ((((uint32_t)h >> 12) & 1u) << 5)
                                  | ((((uint32_t)h >> 5) & 3u) << 3)
                                  | ((((uint32_t)h >> 2) & 7u) << 6);
                    *out_insn = enc_i((int32_t)uimm, 2u, 3u, rd, 0x03u);
                    return true;
                }
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = ((((uint32_t)h >> 12) & 1u) << 5)
                              | ((((uint32_t)h >> 4) & 7u) << 2)
                              | ((((uint32_t)h >> 2) & 3u) << 6);
                *out_insn = enc_i((int32_t)uimm, 2u, 2u, rd, 0x07u);
                return true;
            }
            case 4u: { /* C.JR / C.MV / C.EBREAK / C.JALR / C.ADD */
                bool bit12 = (((uint32_t)h >> 12) & 1u) != 0u;
                if (!bit12) {
                    if (rs2 == 0u) {
                        if (rd == 0u) {
                            return false;
                        }
                        *out_insn = enc_i(0, rd, 0u, 0u, 0x67u); /* JALR x0, 0(rs1) */
                        return true;
                    }
                    *out_insn = enc_r(0x00u, rs2, 0u, 0u, rd, 0x33u); /* ADD rd, x0, rs2 */
                    return true;
                } else {
                    if (rd == 0u && rs2 == 0u) {
                        *out_insn = UINT32_C(0x00100073); /* EBREAK */
                        return true;
                    }
                    if (rs2 == 0u) {
                        *out_insn = enc_i(0, rd, 0u, 1u, 0x67u); /* JALR x1, 0(rs1) */
                        return true;
                    }
                    *out_insn = enc_r(0x00u, rs2, rd, 0u, rd, 0x33u); /* ADD rd, rd, rs2 */
                    return true;
                }
            }
            case 5u: { /* C.FSDSP */
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = ((((uint32_t)h >> 10) & 7u) << 3)
                              | ((((uint32_t)h >> 7) & 7u) << 6);
                *out_insn = enc_s((int32_t)uimm, rs2, 2u, 3u, 0x27u);
                return true;
            }
            case 6u: { /* C.SWSP */
                uint32_t uimm = ((((uint32_t)h >> 9) & 0xFu) << 2)
                              | ((((uint32_t)h >> 7) & 3u) << 6);
                *out_insn = enc_s((int32_t)uimm, rs2, 2u, 2u, 0x23u);
                return true;
            }
            case 7u: { /* RV32: C.FSWSP, RV64: C.SDSP */
                if (cpu->is_rv64) {
                    uint32_t uimm = ((((uint32_t)h >> 10) & 7u) << 3)
                                  | ((((uint32_t)h >> 7) & 7u) << 6);
                    *out_insn = enc_s((int32_t)uimm, rs2, 2u, 3u, 0x23u);
                    return true;
                }
                if (!cpu->has_fd) {
                    return false;
                }
                uint32_t uimm = ((((uint32_t)h >> 9) & 0xFu) << 2)
                              | ((((uint32_t)h >> 7) & 3u) << 6);
                *out_insn = enc_s((int32_t)uimm, rs2, 2u, 2u, 0x27u);
                return true;
            }
            default:
                return false;
        }
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* CSR Read / Write                                                           */
/* -------------------------------------------------------------------------- */

static bool csr_read(const rv_cpu_t *cpu, uint32_t csr, uint64_t *val) {
    switch (csr) {
        case 0x001u: /* fflags */
            if (!cpu->has_fd) return false;
            *val = cpu->fcsr & 0x1Fu;
            return true;
        case 0x002u: /* frm */
            if (!cpu->has_fd) return false;
            *val = (cpu->fcsr >> 5) & 0x7u;
            return true;
        case 0x003u: /* fcsr */
            if (!cpu->has_fd) return false;
            *val = cpu->fcsr & 0xFFu;
            return true;
        case 0x300u: *val = cpu->mstatus; return true;
        case 0x301u: /* misa */
            if (cpu->is_rv64) {
                *val = (UINT64_C(2) << 62) | (1u << 0) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 12);
            } else if (cpu->is_rve) {
                *val = (UINT64_C(1) << 30) | (1u << 2) | (1u << 4);
            } else {
                *val = (UINT64_C(1) << 30) | (1u << 0) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 12);
            }
            return true;
        case 0x304u: *val = cpu->mie; return true;
        case 0x305u: *val = cpu->mtvec; return true;
        case 0x340u: *val = cpu->mscratch; return true;
        case 0x341u: *val = cpu->mepc; return true;
        case 0x342u: *val = cpu->mcause; return true;
        case 0x343u: *val = cpu->mtval; return true;
        case 0x344u: *val = cpu->mip; return true;
        case 0xB00u:
        case 0xC00u:
        case 0xC01u:
            *val = mask_xlen(cpu, cpu->cycle);
            return true;
        case 0xB80u:
        case 0xC80u:
        case 0xC81u:
            if (cpu->is_rv64) return false;
            *val = (cpu->cycle >> 32) & UINT64_C(0xFFFFFFFF);
            return true;
        case 0xB02u:
        case 0xC02u:
            *val = mask_xlen(cpu, cpu->insns);
            return true;
        case 0xB82u:
        case 0xC82u:
            if (cpu->is_rv64) return false;
            *val = (cpu->insns >> 32) & UINT64_C(0xFFFFFFFF);
            return true;
        case 0xF11u:
        case 0xF12u:
        case 0xF13u:
        case 0xF14u:
            *val = 0u;
            return true;
        default:
            return false;
    }
}

static bool csr_write(rv_cpu_t *cpu, uint32_t csr, uint64_t val) {
    if (((csr >> 10) & 3u) == 3u) {
        return false; /* Read-only CSR (includes unimp = csrrw x0, cycle, x0) */
    }
    switch (csr) {
        case 0x001u: /* fflags */
            if (!cpu->has_fd) return false;
            cpu->fcsr = (cpu->fcsr & ~0x1Fu) | ((uint32_t)val & 0x1Fu);
            return true;
        case 0x002u: /* frm */
            if (!cpu->has_fd) return false;
            cpu->fcsr = (cpu->fcsr & ~0xE0u) | (((uint32_t)val & 0x7u) << 5);
            return true;
        case 0x003u: /* fcsr */
            if (!cpu->has_fd) return false;
            cpu->fcsr = (uint32_t)val & 0xFFu;
            return true;
        case 0x300u: cpu->mstatus = mask_xlen(cpu, val); return true;
        case 0x301u: return true; /* misa WARL ignore */
        case 0x304u: cpu->mie = mask_xlen(cpu, val); return true;
        case 0x305u: cpu->mtvec = mask_xlen(cpu, val); return true;
        case 0x340u: cpu->mscratch = mask_xlen(cpu, val); return true;
        case 0x341u: cpu->mepc = mask_xlen(cpu, val); return true;
        case 0x342u: cpu->mcause = mask_xlen(cpu, val); return true;
        case 0x343u: cpu->mtval = mask_xlen(cpu, val); return true;
        case 0x344u: cpu->mip = mask_xlen(cpu, val); return true;
        case 0xB00u:
        case 0xB80u:
        case 0xB02u:
        case 0xB82u:
            return true; /* allow counter writes without perturbing simulator cycle count */
        default:
            return false;
    }
}

/* -------------------------------------------------------------------------- */
/* Single-Instruction Fetch, Decode, Scoreboard & Execute                     */
/* -------------------------------------------------------------------------- */

static inline bool rve_bad_reg(const rv_cpu_t *cpu, uint32_t r) {
    return cpu->is_rve && r >= 16u;
}

static uint32_t resolve_rm(const rv_cpu_t *cpu, uint32_t rm) {
    if (rm == 7u) {
        return (cpu->fcsr >> 5) & 7u;
    }
    return rm;
}

static void rv_step(rv_cpu_t *cpu) {
    /* Fetch 16-bit halfword first to detect RVC */
    if ((cpu->pc & 1u) != 0u || !ram_check(cpu, cpu->pc, 2u)) {
        take_trap(cpu, 1u, cpu->pc);
        return;
    }

    uint16_t h0 = rd_le16(cpu->ram + (cpu->pc - cpu->ram_base));
    uint32_t insn = 0;
    uint32_t ilen = 0;

    /* Issue cycle advance */
    cpu->cycle += 1u;
    cpu->insns += 1u;

    if ((h0 & 3u) != 3u) {
        ilen = 2u;
        if (!expand_rvc(cpu, h0, &insn)) {
            take_trap(cpu, 2u, h0);
            return;
        }
    } else {
        ilen = 4u;
        if (!ram_check(cpu, cpu->pc, 4u)) {
            take_trap(cpu, 1u, cpu->pc);
            return;
        }
        uint16_t h1 = rd_le16(cpu->ram + (cpu->pc + 2u - cpu->ram_base));
        insn = (uint32_t)h0 | ((uint32_t)h1 << 16);
    }

    uint32_t opcode = insn & 0x7Fu;
    uint32_t rd     = (insn >> 7) & 31u;
    uint32_t funct3 = (insn >> 12) & 7u;
    uint32_t rs1    = (insn >> 15) & 31u;
    uint32_t rs2    = (insn >> 20) & 31u;
    uint32_t funct7 = (insn >> 25) & 0x7Fu;

    uint64_t next_pc = mask_xlen(cpu, cpu->pc + ilen);

    switch (opcode) {
        case 0x37u: { /* LUI */
            if (rve_bad_reg(cpu, rd)) { take_trap(cpu, 2u, insn); return; }
            int64_t imm = (int64_t)(int32_t)(insn & UINT32_C(0xFFFFF000));
            write_gpr(cpu, rd, (uint64_t)imm);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = next_pc;
            return;
        }

        case 0x17u: { /* AUIPC */
            if (rve_bad_reg(cpu, rd)) { take_trap(cpu, 2u, insn); return; }
            int64_t imm = (int64_t)(int32_t)(insn & UINT32_C(0xFFFFF000));
            write_gpr(cpu, rd, cpu->pc + (uint64_t)imm);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = next_pc;
            return;
        }

        case 0x6Fu: { /* JAL */
            if (rve_bad_reg(cpu, rd)) { take_trap(cpu, 2u, insn); return; }
            uint32_t imm_u = (((insn >> 31) & 1u) << 20)
                           | (((insn >> 21) & 0x3FFu) << 1)
                           | (((insn >> 20) & 1u) << 11)
                           | (((insn >> 12) & 0xFFu) << 12);
            int64_t imm = sext_bits(imm_u, 21u);
            write_gpr(cpu, rd, next_pc);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = mask_xlen(cpu, cpu->pc + (uint64_t)imm);
            add_br_pen(cpu, 1u);
            return;
        }

        case 0x67u: { /* JALR */
            if (funct3 != 0u || rve_bad_reg(cpu, rd) || rve_bad_reg(cpu, rs1)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            int64_t imm = sext_bits(insn >> 20, 12u);
            uint64_t target = mask_xlen(cpu, (cpu->x[rs1] + (uint64_t)imm) & ~UINT64_C(1));
            write_gpr(cpu, rd, next_pc);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = target;
            add_br_pen(cpu, 2u);
            return;
        }

        case 0x63u: { /* BRANCH */
            if (rve_bad_reg(cpu, rs1) || rve_bad_reg(cpu, rs2)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            stall_gpr(cpu, rs2);
            uint64_t u1 = cpu->x[rs1];
            uint64_t u2 = cpu->x[rs2];
            int64_t s1 = sext_xlen(cpu, u1);
            int64_t s2 = sext_xlen(cpu, u2);
            bool taken = false;
            switch (funct3) {
                case 0u: taken = (u1 == u2); break; /* BEQ  */
                case 1u: taken = (u1 != u2); break; /* BNE  */
                case 4u: taken = (s1 < s2);  break; /* BLT  */
                case 5u: taken = (s1 >= s2); break; /* BGE  */
                case 6u: taken = (u1 < u2);  break; /* BLTU */
                case 7u: taken = (u1 >= u2); break; /* BGEU */
                default: take_trap(cpu, 2u, insn); return;
            }
            if (taken) {
                uint32_t imm_u = (((insn >> 31) & 1u) << 12)
                               | (((insn >> 25) & 0x3Fu) << 5)
                               | (((insn >> 8) & 0xFu) << 1)
                               | (((insn >> 7) & 1u) << 11);
                int64_t imm = sext_bits(imm_u, 13u);
                cpu->pc = mask_xlen(cpu, cpu->pc + (uint64_t)imm);
                add_br_pen(cpu, 2u);
            } else {
                cpu->pc = next_pc;
            }
            return;
        }

        case 0x03u: { /* LOAD */
            if (rve_bad_reg(cpu, rd) || rve_bad_reg(cpu, rs1)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            int64_t imm = sext_bits(insn >> 20, 12u);
            uint64_t addr = mask_xlen(cpu, cpu->x[rs1] + (uint64_t)imm);
            uint64_t raw = 0;
            uint64_t val = 0;
            bool ok = false;
            switch (funct3) {
                case 0u: ok = mem_read(cpu, addr, 1u, &raw); val = (uint64_t)(int64_t)(int8_t)(uint8_t)raw; break;
                case 1u: ok = mem_read(cpu, addr, 2u, &raw); val = (uint64_t)(int64_t)(int16_t)(uint16_t)raw; break;
                case 2u: ok = mem_read(cpu, addr, 4u, &raw); val = (uint64_t)(int64_t)(int32_t)(uint32_t)raw; break;
                case 3u:
                    if (!cpu->is_rv64) { take_trap(cpu, 2u, insn); return; }
                    ok = mem_read(cpu, addr, 8u, &raw); val = raw; break;
                case 4u: ok = mem_read(cpu, addr, 1u, &raw); val = raw & 0xFFu; break;
                case 5u: ok = mem_read(cpu, addr, 2u, &raw); val = raw & 0xFFFFu; break;
                case 6u:
                    if (!cpu->is_rv64) { take_trap(cpu, 2u, insn); return; }
                    ok = mem_read(cpu, addr, 4u, &raw); val = raw & UINT64_C(0xFFFFFFFF); break;
                default: take_trap(cpu, 2u, insn); return;
            }
            if (!ok) {
                take_trap(cpu, 5u, addr);
                return;
            }
            write_gpr(cpu, rd, val);
            set_gpr_ready(cpu, rd, 2u); /* 1-cycle load-use hazard if consumed next cycle */
            cpu->pc = next_pc;
            return;
        }

        case 0x23u: { /* STORE */
            if (rve_bad_reg(cpu, rs1) || rve_bad_reg(cpu, rs2)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            stall_gpr(cpu, rs2);
            uint32_t imm_u = (((insn >> 25) & 0x7Fu) << 5) | ((insn >> 7) & 0x1Fu);
            int64_t imm = sext_bits(imm_u, 12u);
            uint64_t addr = mask_xlen(cpu, cpu->x[rs1] + (uint64_t)imm);
            uint32_t sz = 0;
            switch (funct3) {
                case 0u: sz = 1u; break;
                case 1u: sz = 2u; break;
                case 2u: sz = 4u; break;
                case 3u:
                    if (!cpu->is_rv64) { take_trap(cpu, 2u, insn); return; }
                    sz = 8u; break;
                default: take_trap(cpu, 2u, insn); return;
            }
            if (!mem_write(cpu, addr, sz, cpu->x[rs2])) {
                take_trap(cpu, 7u, addr);
                return;
            }
            cpu->pc = next_pc;
            return;
        }

        case 0x13u: { /* OP-IMM */
            if (rve_bad_reg(cpu, rd) || rve_bad_reg(cpu, rs1)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            int64_t imm = sext_bits(insn >> 20, 12u);
            uint64_t u1 = cpu->x[rs1];
            int64_t s1 = sext_xlen(cpu, u1);
            uint64_t res = 0;
            switch (funct3) {
                case 0u: res = u1 + (uint64_t)imm; break;                         /* ADDI  */
                case 2u: res = (s1 < imm) ? 1u : 0u; break;                       /* SLTI  */
                case 3u: res = (u1 < mask_xlen(cpu, (uint64_t)imm)) ? 1u : 0u; break; /* SLTIU */
                case 4u: res = u1 ^ (uint64_t)imm; break;                         /* XORI  */
                case 6u: res = u1 | (uint64_t)imm; break;                         /* ORI   */
                case 7u: res = u1 & (uint64_t)imm; break;                         /* ANDI  */
                case 1u: { /* SLLI */
                    uint32_t top = cpu->is_rv64 ? (insn >> 26) : (insn >> 25);
                    if (top != 0u) { take_trap(cpu, 2u, insn); return; }
                    uint32_t sh = (insn >> 20) & (cpu->is_rv64 ? 63u : 31u);
                    res = u1 << sh;
                    break;
                }
                case 5u: { /* SRLI / SRAI */
                    uint32_t top = cpu->is_rv64 ? (insn >> 26) : (insn >> 25);
                    uint32_t sh = (insn >> 20) & (cpu->is_rv64 ? 63u : 31u);
                    if (top == 0u) {
                        res = u1 >> sh;
                    } else if (top == (cpu->is_rv64 ? 0x10u : 0x20u)) {
                        res = (uint64_t)(s1 >> sh);
                    } else {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    break;
                }
                default:
                    take_trap(cpu, 2u, insn);
                    return;
            }
            write_gpr(cpu, rd, res);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = next_pc;
            return;
        }

        case 0x1Bu: { /* OP-IMM-32 (RV64) */
            if (!cpu->is_rv64) { take_trap(cpu, 2u, insn); return; }
            stall_gpr(cpu, rs1);
            int32_t imm = (int32_t)sext_bits(insn >> 20, 12u);
            uint32_t u1 = (uint32_t)cpu->x[rs1];
            uint32_t res32 = 0;
            switch (funct3) {
                case 0u: res32 = u1 + (uint32_t)imm; break; /* ADDIW */
                case 1u: /* SLLIW */
                    if (funct7 != 0u) { take_trap(cpu, 2u, insn); return; }
                    res32 = u1 << (rs2 & 31u);
                    break;
                case 5u: /* SRLIW / SRAIW */
                    if (funct7 == 0x00u) {
                        res32 = u1 >> (rs2 & 31u);
                    } else if (funct7 == 0x20u) {
                        res32 = (uint32_t)((int32_t)u1 >> (rs2 & 31u));
                    } else {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    break;
                default:
                    take_trap(cpu, 2u, insn);
                    return;
            }
            write_gpr(cpu, rd, (uint64_t)(int64_t)(int32_t)res32);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = next_pc;
            return;
        }

        case 0x33u: { /* OP & M-extension */
            if (rve_bad_reg(cpu, rd) || rve_bad_reg(cpu, rs1) || rve_bad_reg(cpu, rs2)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            stall_gpr(cpu, rs1);
            stall_gpr(cpu, rs2);
            uint64_t u1 = cpu->x[rs1];
            uint64_t u2 = cpu->x[rs2];
            int64_t s1 = sext_xlen(cpu, u1);
            int64_t s2 = sext_xlen(cpu, u2);
            uint64_t res = 0;
            uint64_t lat = 1u;

            if (funct7 == 0x01u) {
                if (!cpu->has_m) { take_trap(cpu, 2u, insn); return; }
                if (funct3 <= 3u) {
                    /* MUL / MULH / MULHSU / MULHU */
                    lat = 3u;
                    if (cpu->is_rv64) {
                        switch (funct3) {
                            case 0u: res = u1 * u2; break;
                            case 1u: res = mulh64(u1, u2); break;
                            case 2u: res = mulhsu64(u1, u2); break;
                            case 3u: res = mulhu64(u1, u2); break;
                            default: break;
                        }
                    } else {
                        int64_t a_s = (int64_t)(int32_t)(uint32_t)u1;
                        int64_t b_s = (int64_t)(int32_t)(uint32_t)u2;
                        uint64_t a_u = (uint32_t)u1;
                        uint64_t b_u = (uint32_t)u2;
                        switch (funct3) {
                            case 0u: res = (uint64_t)((uint32_t)(a_u * b_u)); break;
                            case 1u: res = (uint64_t)((uint64_t)(a_s * b_s) >> 32); break;
                            case 2u: res = (uint64_t)((uint64_t)(a_s * (int64_t)b_u) >> 32); break;
                            case 3u: res = (a_u * b_u) >> 32; break;
                            default: break;
                        }
                    }
                } else {
                    /* DIV / DIVU / REM / REMU */
                    stall_until(cpu, cpu->div_ready);
                    lat = cpu->is_rv64 ? 66u : 34u;
                    cpu->div_ready = cpu->cycle + lat;
                    if (cpu->is_rv64) {
                        switch (funct3) {
                            case 4u: /* DIV */
                                if (s2 == 0) res = ~UINT64_C(0);
                                else if (s1 == INT64_MIN && s2 == -1) res = (uint64_t)INT64_MIN;
                                else res = (uint64_t)(s1 / s2);
                                break;
                            case 5u: /* DIVU */
                                res = (u2 == 0u) ? ~UINT64_C(0) : (u1 / u2);
                                break;
                            case 6u: /* REM */
                                if (s2 == 0) res = (uint64_t)s1;
                                else if (s1 == INT64_MIN && s2 == -1) res = 0u;
                                else res = (uint64_t)(s1 % s2);
                                break;
                            case 7u: /* REMU */
                                res = (u2 == 0u) ? u1 : (u1 % u2);
                                break;
                            default: break;
                        }
                    } else {
                        int32_t a32 = (int32_t)(uint32_t)u1;
                        int32_t b32 = (int32_t)(uint32_t)u2;
                        uint32_t ua32 = (uint32_t)u1;
                        uint32_t ub32 = (uint32_t)u2;
                        switch (funct3) {
                            case 4u: /* DIV */
                                if (b32 == 0) res = UINT32_MAX;
                                else if (a32 == INT32_MIN && b32 == -1) res = (uint32_t)INT32_MIN;
                                else res = (uint32_t)(a32 / b32);
                                break;
                            case 5u: /* DIVU */
                                res = (ub32 == 0u) ? UINT32_MAX : (ua32 / ub32);
                                break;
                            case 6u: /* REM */
                                if (b32 == 0) res = ua32;
                                else if (a32 == INT32_MIN && b32 == -1) res = 0u;
                                else res = (uint32_t)(a32 % b32);
                                break;
                            case 7u: /* REMU */
                                res = (ub32 == 0u) ? ua32 : (ua32 % ub32);
                                break;
                            default: break;
                        }
                    }
                }
            } else if (funct7 == 0x00u) {
                uint32_t sh = (uint32_t)u2 & (cpu->is_rv64 ? 63u : 31u);
                switch (funct3) {
                    case 0u: res = u1 + u2; break;                 /* ADD  */
                    case 1u: res = u1 << sh; break;                /* SLL  */
                    case 2u: res = (s1 < s2) ? 1u : 0u; break;     /* SLT  */
                    case 3u: res = (u1 < u2) ? 1u : 0u; break;     /* SLTU */
                    case 4u: res = u1 ^ u2; break;                 /* XOR  */
                    case 5u: res = u1 >> sh; break;                /* SRL  */
                    case 6u: res = u1 | u2; break;                 /* OR   */
                    case 7u: res = u1 & u2; break;                 /* AND  */
                    default: take_trap(cpu, 2u, insn); return;
                }
            } else if (funct7 == 0x20u) {
                uint32_t sh = (uint32_t)u2 & (cpu->is_rv64 ? 63u : 31u);
                if (funct3 == 0u) {
                    res = u1 - u2; /* SUB */
                } else if (funct3 == 5u) {
                    res = (uint64_t)(s1 >> sh); /* SRA */
                } else {
                    take_trap(cpu, 2u, insn);
                    return;
                }
            } else {
                take_trap(cpu, 2u, insn);
                return;
            }
            write_gpr(cpu, rd, res);
            set_gpr_ready(cpu, rd, lat);
            cpu->pc = next_pc;
            return;
        }

        case 0x3Bu: { /* OP-32 & M-extension W ops (RV64) */
            if (!cpu->is_rv64) { take_trap(cpu, 2u, insn); return; }
            stall_gpr(cpu, rs1);
            stall_gpr(cpu, rs2);
            uint32_t ua = (uint32_t)cpu->x[rs1];
            uint32_t ub = (uint32_t)cpu->x[rs2];
            int32_t sa = (int32_t)ua;
            int32_t sb = (int32_t)ub;
            uint32_t res32 = 0;
            uint64_t lat = 1u;

            if (funct7 == 0x01u) {
                if (!cpu->has_m) { take_trap(cpu, 2u, insn); return; }
                switch (funct3) {
                    case 0u: /* MULW */
                        res32 = ua * ub;
                        lat = 3u;
                        break;
                    case 4u: /* DIVW */
                        stall_until(cpu, cpu->div_ready);
                        lat = 34u;
                        cpu->div_ready = cpu->cycle + lat;
                        if (sb == 0) res32 = UINT32_MAX;
                        else if (sa == INT32_MIN && sb == -1) res32 = (uint32_t)INT32_MIN;
                        else res32 = (uint32_t)(sa / sb);
                        break;
                    case 5u: /* DIVUW */
                        stall_until(cpu, cpu->div_ready);
                        lat = 34u;
                        cpu->div_ready = cpu->cycle + lat;
                        res32 = (ub == 0u) ? UINT32_MAX : (ua / ub);
                        break;
                    case 6u: /* REMW */
                        stall_until(cpu, cpu->div_ready);
                        lat = 34u;
                        cpu->div_ready = cpu->cycle + lat;
                        if (sb == 0) res32 = ua;
                        else if (sa == INT32_MIN && sb == -1) res32 = 0u;
                        else res32 = (uint32_t)(sa % sb);
                        break;
                    case 7u: /* REMUW */
                        stall_until(cpu, cpu->div_ready);
                        lat = 34u;
                        cpu->div_ready = cpu->cycle + lat;
                        res32 = (ub == 0u) ? ua : (ua % ub);
                        break;
                    default:
                        take_trap(cpu, 2u, insn);
                        return;
                }
            } else if (funct7 == 0x00u) {
                uint32_t sh = ub & 31u;
                switch (funct3) {
                    case 0u: res32 = ua + ub; break;   /* ADDW */
                    case 1u: res32 = ua << sh; break;  /* SLLW */
                    case 5u: res32 = ua >> sh; break;  /* SRLW */
                    default: take_trap(cpu, 2u, insn); return;
                }
            } else if (funct7 == 0x20u) {
                uint32_t sh = ub & 31u;
                if (funct3 == 0u) {
                    res32 = ua - ub; /* SUBW */
                } else if (funct3 == 5u) {
                    res32 = (uint32_t)(sa >> sh); /* SRAW */
                } else {
                    take_trap(cpu, 2u, insn);
                    return;
                }
            } else {
                take_trap(cpu, 2u, insn);
                return;
            }
            write_gpr(cpu, rd, (uint64_t)(int64_t)(int32_t)res32);
            set_gpr_ready(cpu, rd, lat);
            cpu->pc = next_pc;
            return;
        }

        case 0x0Fu: { /* FENCE / FENCE.I */
            if (funct3 == 0u || funct3 == 1u) {
                cpu->pc = next_pc;
                return;
            }
            take_trap(cpu, 2u, insn);
            return;
        }

        case 0x2Fu: { /* A extension: LR / SC / AMO */
            if (!cpu->has_a) { take_trap(cpu, 2u, insn); return; }
            if (funct3 != 2u && !(funct3 == 3u && cpu->is_rv64)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            uint32_t f5 = insn >> 27;
            uint32_t sz = (funct3 == 2u) ? 4u : 8u;
            stall_gpr(cpu, rs1);
            if (f5 != 0x02u) {
                stall_gpr(cpu, rs2);
            }
            uint64_t addr = mask_xlen(cpu, cpu->x[rs1]);
            if (f5 == 0x02u) {
                /* LR */
                if (rs2 != 0u) { take_trap(cpu, 2u, insn); return; }
                uint64_t raw = 0;
                if (!mem_read(cpu, addr, sz, &raw)) { take_trap(cpu, 5u, addr); return; }
                cpu->resv_valid = true;
                cpu->resv_addr = addr;
                uint64_t val = (sz == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)raw : raw;
                write_gpr(cpu, rd, val);
                set_gpr_ready(cpu, rd, 2u);
                cpu->pc = next_pc;
                return;
            }
            if (f5 == 0x03u) {
                /* SC */
                uint64_t res = 1u;
                if (cpu->resv_valid && cpu->resv_addr == addr) {
                    if (!mem_write(cpu, addr, sz, cpu->x[rs2])) {
                        cpu->resv_valid = false;
                        take_trap(cpu, 7u, addr);
                        return;
                    }
                    res = 0u;
                }
                cpu->resv_valid = false;
                write_gpr(cpu, rd, res);
                set_gpr_ready(cpu, rd, 2u);
                cpu->pc = next_pc;
                return;
            }
            uint64_t old_raw = 0;
            if (!mem_read(cpu, addr, sz, &old_raw)) { take_trap(cpu, 5u, addr); return; }
            uint64_t old_val = (sz == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)old_raw : old_raw;
            uint64_t src_val = (sz == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)cpu->x[rs2] : cpu->x[rs2];
            uint64_t old_u = (sz == 4u) ? (old_raw & UINT64_C(0xFFFFFFFF)) : old_raw;
            uint64_t src_u = (sz == 4u) ? (cpu->x[rs2] & UINT64_C(0xFFFFFFFF)) : cpu->x[rs2];
            uint64_t new_val = 0;
            switch (f5) {
                case 0x01u: new_val = src_val; break;                                             /* AMOSWAP */
                case 0x00u: new_val = old_val + src_val; break;                                   /* AMOADD  */
                case 0x04u: new_val = old_val ^ src_val; break;                                   /* AMOXOR  */
                case 0x0Cu: new_val = old_val & src_val; break;                                   /* AMOAND  */
                case 0x08u: new_val = old_val | src_val; break;                                   /* AMOOR   */
                case 0x10u: new_val = ((int64_t)old_val < (int64_t)src_val) ? old_val : src_val; break; /* AMOMIN */
                case 0x14u: new_val = ((int64_t)old_val > (int64_t)src_val) ? old_val : src_val; break; /* AMOMAX */
                case 0x18u: new_val = (old_u < src_u) ? old_u : src_u; break;                     /* AMOMINU */
                case 0x1Cu: new_val = (old_u > src_u) ? old_u : src_u; break;                     /* AMOMAXU */
                default: take_trap(cpu, 2u, insn); return;
            }
            if (!mem_write(cpu, addr, sz, new_val)) { take_trap(cpu, 7u, addr); return; }
            write_gpr(cpu, rd, old_val);
            set_gpr_ready(cpu, rd, 2u);
            cpu->pc = next_pc;
            return;
        }

        case 0x07u: { /* LOAD-FP: FLW / FLD */
            if (!cpu->has_fd) { take_trap(cpu, 2u, insn); return; }
            stall_gpr(cpu, rs1);
            int64_t imm = sext_bits(insn >> 20, 12u);
            uint64_t addr = mask_xlen(cpu, cpu->x[rs1] + (uint64_t)imm);
            uint64_t raw = 0;
            if (funct3 == 2u) {
                if (!mem_read(cpu, addr, 4u, &raw)) { take_trap(cpu, 5u, addr); return; }
                cpu->f[rd] = f32_box((uint32_t)raw);
            } else if (funct3 == 3u) {
                if (!cpu->has_d) { take_trap(cpu, 2u, insn); return; }
                if (!mem_read(cpu, addr, 8u, &raw)) { take_trap(cpu, 5u, addr); return; }
                cpu->f[rd] = raw;
            } else {
                take_trap(cpu, 2u, insn);
                return;
            }
            set_fpr_ready(cpu, rd, 3u); /* 2-cycle FP load-use latency */
            cpu->pc = next_pc;
            return;
        }

        case 0x27u: { /* STORE-FP: FSW / FSD */
            if (!cpu->has_fd) { take_trap(cpu, 2u, insn); return; }
            stall_gpr(cpu, rs1);
            stall_fpr(cpu, rs2);
            uint32_t imm_u = (((insn >> 25) & 0x7Fu) << 5) | ((insn >> 7) & 0x1Fu);
            int64_t imm = sext_bits(imm_u, 12u);
            uint64_t addr = mask_xlen(cpu, cpu->x[rs1] + (uint64_t)imm);
            if (funct3 == 2u) {
                if (!mem_write(cpu, addr, 4u, cpu->f[rs2] & UINT64_C(0xFFFFFFFF))) {
                    take_trap(cpu, 7u, addr);
                    return;
                }
            } else if (funct3 == 3u) {
                if (!cpu->has_d) { take_trap(cpu, 2u, insn); return; }
                if (!mem_write(cpu, addr, 8u, cpu->f[rs2])) {
                    take_trap(cpu, 7u, addr);
                    return;
                }
            } else {
                take_trap(cpu, 2u, insn);
                return;
            }
            cpu->pc = next_pc;
            return;
        }

        case 0x43u: /* FMADD  */
        case 0x47u: /* FMSUB  */
        case 0x4Bu: /* FNMSUB */
        case 0x4Fu: /* FNMADD */ {
            if (!cpu->has_fd) { take_trap(cpu, 2u, insn); return; }
            uint32_t fmt = (insn >> 25) & 3u;
            uint32_t rs3 = (insn >> 27) & 31u;
            if (fmt != 0u && fmt != 1u) { take_trap(cpu, 2u, insn); return; }
            if (fmt == 1u && !cpu->has_d) { take_trap(cpu, 2u, insn); return; }
            stall_fpr(cpu, rs1);
            stall_fpr(cpu, rs2);
            stall_fpr(cpu, rs3);
            bool neg_ab = (opcode == 0x4Bu || opcode == 0x4Fu);
            bool neg_c  = (opcode == 0x47u || opcode == 0x4Fu);
            if (fmt == 0u) {
                uint32_t ua = f32_unbox(cpu->f[rs1]);
                uint32_t ub = f32_unbox(cpu->f[rs2]);
                uint32_t uc = f32_unbox(cpu->f[rs3]);
                if (neg_ab) ua ^= UINT32_C(0x80000000);
                if (neg_c)  uc ^= UINT32_C(0x80000000);
                cpu->f[rd] = f32_box(f32_fma_u32(ua, ub, uc));
            } else {
                uint64_t ua = cpu->f[rs1];
                uint64_t ub = cpu->f[rs2];
                uint64_t uc = cpu->f[rs3];
                if (neg_ab) ua ^= UINT64_C(0x8000000000000000);
                if (neg_c)  uc ^= UINT64_C(0x8000000000000000);
                cpu->f[rd] = f64_fma_u64(ua, ub, uc);
            }
            set_fpr_ready(cpu, rd, 5u);
            cpu->pc = next_pc;
            return;
        }

        case 0x53u: { /* OP-FP */
            if (!cpu->has_fd) { take_trap(cpu, 2u, insn); return; }
            uint32_t fmt = funct7 & 3u;
            uint32_t op5 = funct7 >> 2;
            uint32_t rm = funct3;
            if (fmt != 0u && fmt != 1u) { take_trap(cpu, 2u, insn); return; }
            if (fmt == 1u && !cpu->has_d) { take_trap(cpu, 2u, insn); return; }

            switch (op5) {
                case 0x00u: /* FADD */
                case 0x01u: /* FSUB */
                case 0x02u: /* FMUL */
                case 0x03u: /* FDIV */ {
                    stall_fpr(cpu, rs1);
                    stall_fpr(cpu, rs2);
                    uint64_t lat = 4u;
                    if (op5 == 0x03u) {
                        stall_until(cpu, cpu->fdiv_ready);
                        lat = (fmt == 0u) ? 14u : 24u;
                        cpu->fdiv_ready = cpu->cycle + lat;
                    }
                    if (fmt == 0u) {
                        float a = u32_to_f32(f32_unbox(cpu->f[rs1]));
                        float b = u32_to_f32(f32_unbox(cpu->f[rs2]));
                        float r = 0.0f;
                        if (op5 == 0x00u) r = a + b;
                        else if (op5 == 0x01u) r = a - b;
                        else if (op5 == 0x02u) r = a * b;
                        else r = a / b;
                        cpu->f[rd] = f32_box(f32_canon(f32_to_u32(r)));
                    } else {
                        double a = u64_to_f64(cpu->f[rs1]);
                        double b = u64_to_f64(cpu->f[rs2]);
                        double r = 0.0;
                        if (op5 == 0x00u) r = a + b;
                        else if (op5 == 0x01u) r = a - b;
                        else if (op5 == 0x02u) r = a * b;
                        else r = a / b;
                        cpu->f[rd] = f64_canon(f64_to_u64(r));
                    }
                    set_fpr_ready(cpu, rd, lat);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x0Bu: { /* FSQRT */
                    if (rs2 != 0u) { take_trap(cpu, 2u, insn); return; }
                    stall_fpr(cpu, rs1);
                    stall_until(cpu, cpu->fdiv_ready);
                    uint64_t lat = (fmt == 0u) ? 14u : 24u;
                    cpu->fdiv_ready = cpu->cycle + lat;
                    if (fmt == 0u) {
                        cpu->f[rd] = f32_box(f32_sqrt_u32(f32_unbox(cpu->f[rs1])));
                    } else {
                        cpu->f[rd] = f64_sqrt_u64(cpu->f[rs1]);
                    }
                    set_fpr_ready(cpu, rd, lat);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x04u: { /* FSGNJ / FSGNJN / FSGNJX */
                    if (rm > 2u) { take_trap(cpu, 2u, insn); return; }
                    stall_fpr(cpu, rs1);
                    stall_fpr(cpu, rs2);
                    if (fmt == 0u) {
                        uint32_t ua = f32_unbox(cpu->f[rs1]);
                        uint32_t ub = f32_unbox(cpu->f[rs2]);
                        uint32_t sign = 0;
                        if (rm == 0u) sign = ub & UINT32_C(0x80000000);
                        else if (rm == 1u) sign = (~ub) & UINT32_C(0x80000000);
                        else sign = (ua ^ ub) & UINT32_C(0x80000000);
                        cpu->f[rd] = f32_box((ua & UINT32_C(0x7FFFFFFF)) | sign);
                    } else {
                        uint64_t ua = cpu->f[rs1];
                        uint64_t ub = cpu->f[rs2];
                        uint64_t sign = 0;
                        if (rm == 0u) sign = ub & UINT64_C(0x8000000000000000);
                        else if (rm == 1u) sign = (~ub) & UINT64_C(0x8000000000000000);
                        else sign = (ua ^ ub) & UINT64_C(0x8000000000000000);
                        cpu->f[rd] = (ua & UINT64_C(0x7FFFFFFFFFFFFFFF)) | sign;
                    }
                    set_fpr_ready(cpu, rd, 1u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x05u: { /* FMIN / FMAX */
                    if (rm > 1u) { take_trap(cpu, 2u, insn); return; }
                    stall_fpr(cpu, rs1);
                    stall_fpr(cpu, rs2);
                    if (fmt == 0u) {
                        cpu->f[rd] = f32_box(f32_minmax(f32_unbox(cpu->f[rs1]),
                                                        f32_unbox(cpu->f[rs2]), rm == 1u));
                    } else {
                        cpu->f[rd] = f64_minmax(cpu->f[rs1], cpu->f[rs2], rm == 1u);
                    }
                    set_fpr_ready(cpu, rd, 1u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x08u: { /* FCVT.S.D / FCVT.D.S */
                    stall_fpr(cpu, rs1);
                    if (fmt == 0u && rs2 == 1u) {
                        /* FCVT.S.D */
                        double d = u64_to_f64(cpu->f[rs1]);
                        cpu->f[rd] = f32_box(f32_canon(f32_to_u32((float)d)));
                    } else if (fmt == 1u && rs2 == 0u) {
                        /* FCVT.D.S */
                        float f = u32_to_f32(f32_unbox(cpu->f[rs1]));
                        cpu->f[rd] = f64_canon(f64_to_u64((double)f));
                    } else {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    set_fpr_ready(cpu, rd, 2u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x14u: { /* FEQ / FLT / FLE */
                    if (rm > 2u) { take_trap(cpu, 2u, insn); return; }
                    stall_fpr(cpu, rs1);
                    stall_fpr(cpu, rs2);
                    uint64_t res = 0;
                    if (fmt == 0u) {
                        uint32_t ua = f32_unbox(cpu->f[rs1]);
                        uint32_t ub = f32_unbox(cpu->f[rs2]);
                        if (!f32_is_nan(ua) && !f32_is_nan(ub)) {
                            float fa = u32_to_f32(ua);
                            float fb = u32_to_f32(ub);
                            if (rm == 2u) res = (fa == fb) ? 1u : 0u;
                            else if (rm == 1u) res = (fa < fb) ? 1u : 0u;
                            else res = (fa <= fb) ? 1u : 0u;
                        }
                    } else {
                        uint64_t ua = cpu->f[rs1];
                        uint64_t ub = cpu->f[rs2];
                        if (!f64_is_nan(ua) && !f64_is_nan(ub)) {
                            double da = u64_to_f64(ua);
                            double db = u64_to_f64(ub);
                            if (rm == 2u) res = (da == db) ? 1u : 0u;
                            else if (rm == 1u) res = (da < db) ? 1u : 0u;
                            else res = (da <= db) ? 1u : 0u;
                        }
                    }
                    write_gpr(cpu, rd, res);
                    set_gpr_ready(cpu, rd, 2u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x18u: { /* FCVT.W/WU/L/LU.S/D */
                    if (rs2 > 3u || (rs2 >= 2u && !cpu->is_rv64)) {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    stall_fpr(cpu, rs1);
                    uint64_t d_bits;
                    if (fmt == 0u) {
                        uint32_t ua = f32_unbox(cpu->f[rs1]);
                        if (f32_is_nan(ua)) {
                            d_bits = F64_QNAN;
                        } else {
                            d_bits = f64_to_u64((double)u32_to_f32(ua));
                        }
                    } else {
                        d_bits = cpu->f[rs1];
                    }
                    uint32_t eff_rm = resolve_rm(cpu, rm);
                    bool is_signed = (rs2 == 0u || rs2 == 2u);
                    bool is_64 = (rs2 >= 2u);
                    uint64_t res = fcvt_f64_to_int(d_bits, is_signed, is_64, eff_rm);
                    write_gpr(cpu, rd, res);
                    set_gpr_ready(cpu, rd, 2u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x1Au: { /* FCVT.S/D.W/WU/L/LU */
                    if (rs2 > 3u || (rs2 >= 2u && !cpu->is_rv64)) {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    stall_gpr(cpu, rs1);
                    if (fmt == 0u) {
                        float r = 0.0f;
                        switch (rs2) {
                            case 0u: r = (float)(int32_t)(uint32_t)cpu->x[rs1]; break;
                            case 1u: r = (float)(uint32_t)cpu->x[rs1]; break;
                            case 2u: r = (float)(int64_t)cpu->x[rs1]; break;
                            case 3u: r = (float)cpu->x[rs1]; break;
                            default: break;
                        }
                        cpu->f[rd] = f32_box(f32_to_u32(r));
                    } else {
                        double r = 0.0;
                        switch (rs2) {
                            case 0u: r = (double)(int32_t)(uint32_t)cpu->x[rs1]; break;
                            case 1u: r = (double)(uint32_t)cpu->x[rs1]; break;
                            case 2u: r = (double)(int64_t)cpu->x[rs1]; break;
                            case 3u: r = (double)cpu->x[rs1]; break;
                            default: break;
                        }
                        cpu->f[rd] = f64_to_u64(r);
                    }
                    set_fpr_ready(cpu, rd, 2u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x1Cu: { /* FMV.X.W / FCLASS.S / FMV.X.D / FCLASS.D */
                    if (rs2 != 0u) { take_trap(cpu, 2u, insn); return; }
                    stall_fpr(cpu, rs1);
                    if (fmt == 0u && rm == 0u) {
                        /* FMV.X.W (no NaN-box check per spec, sign-extend on RV64) */
                        write_gpr(cpu, rd, (uint64_t)(int64_t)(int32_t)(uint32_t)cpu->f[rs1]);
                    } else if (fmt == 0u && rm == 1u) {
                        write_gpr(cpu, rd, f32_classify(f32_unbox(cpu->f[rs1])));
                    } else if (fmt == 1u && rm == 0u && cpu->is_rv64) {
                        write_gpr(cpu, rd, cpu->f[rs1]);
                    } else if (fmt == 1u && rm == 1u) {
                        write_gpr(cpu, rd, f64_classify(cpu->f[rs1]));
                    } else {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    set_gpr_ready(cpu, rd, 1u);
                    cpu->pc = next_pc;
                    return;
                }

                case 0x1Eu: { /* FMV.W.X / FMV.D.X */
                    if (rs2 != 0u || rm != 0u) { take_trap(cpu, 2u, insn); return; }
                    stall_gpr(cpu, rs1);
                    if (fmt == 0u) {
                        cpu->f[rd] = f32_box((uint32_t)cpu->x[rs1]);
                    } else if (fmt == 1u && cpu->is_rv64) {
                        cpu->f[rd] = cpu->x[rs1];
                    } else {
                        take_trap(cpu, 2u, insn);
                        return;
                    }
                    set_fpr_ready(cpu, rd, 1u);
                    cpu->pc = next_pc;
                    return;
                }

                default:
                    take_trap(cpu, 2u, insn);
                    return;
            }
        }

        case 0x73u: { /* SYSTEM & Zicsr */
            if (funct3 == 0u) {
                if (insn == UINT32_C(0x00000073)) {
                    /* ECALL */
                    take_trap(cpu, 11u, 0u);
                    return;
                }
                if (insn == UINT32_C(0x00100073)) {
                    /* EBREAK (check 32-bit semihosting magic sequence first) */
                    if (ilen == 4u && handle_semihosting(cpu)) {
                        return;
                    }
                    take_trap(cpu, 3u, cpu->pc);
                    return;
                }
                if (insn == UINT32_C(0x30200073)) {
                    /* MRET */
                    cpu->pc = mask_xlen(cpu, cpu->mepc);
                    add_br_pen(cpu, 2u);
                    return;
                }
                if (insn == UINT32_C(0x10500073) || funct7 == 0x09u) {
                    /* WFI / SFENCE.VMA */
                    cpu->pc = next_pc;
                    return;
                }
                take_trap(cpu, 2u, insn);
                return;
            }

            if (rve_bad_reg(cpu, rd)) { take_trap(cpu, 2u, insn); return; }
            bool is_imm = (funct3 & 4u) != 0u;
            if (!is_imm && rve_bad_reg(cpu, rs1)) { take_trap(cpu, 2u, insn); return; }
            if (!is_imm) {
                stall_gpr(cpu, rs1);
            }

            uint32_t csr = (insn >> 20) & 0xFFFu;
            uint64_t src = is_imm ? (uint64_t)rs1 : cpu->x[rs1];
            uint32_t op = funct3 & 3u;
            if (op == 0u) { take_trap(cpu, 2u, insn); return; }

            uint64_t old_val = 0;
            bool need_write = (op == 1u) || (rs1 != 0u);
            if (!csr_read(cpu, csr, &old_val)) {
                take_trap(cpu, 2u, insn);
                return;
            }
            if (need_write) {
                uint64_t new_val = 0;
                if (op == 1u) new_val = src;
                else if (op == 2u) new_val = old_val | src;
                else new_val = old_val & ~src;
                if (!csr_write(cpu, csr, new_val)) {
                    take_trap(cpu, 2u, insn);
                    return;
                }
            }
            write_gpr(cpu, rd, old_val);
            set_gpr_ready(cpu, rd, 1u);
            cpu->pc = next_pc;
            return;
        }

        default:
            take_trap(cpu, 2u, insn);
            return;
    }
}

/* -------------------------------------------------------------------------- */
/* ELF32 / ELF64 Loader                                                       */
/* -------------------------------------------------------------------------- */

static bool load_elf(rv_cpu_t *cpu, const char *path, rv_arch_t req_arch) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "rv_cycle_sim: cannot open '%s'\n", path);
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long fsz_l = ftell(fp);
    if (fsz_l < 52 || fseek(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "rv_cycle_sim: invalid ELF file '%s'\n", path);
        fclose(fp);
        return false;
    }
    size_t fsz = (size_t)fsz_l;
    uint8_t *buf = (uint8_t *)malloc(fsz);
    if (!buf) {
        fprintf(stderr, "rv_cycle_sim: out of memory reading ELF\n");
        fclose(fp);
        return false;
    }
    if (fread(buf, 1u, fsz, fp) != fsz) {
        fprintf(stderr, "rv_cycle_sim: read failed on '%s'\n", path);
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);

    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        fprintf(stderr, "rv_cycle_sim: '%s' is not an ELF file\n", path);
        free(buf);
        return false;
    }
    uint8_t ei_class = buf[4];
    uint8_t ei_data = buf[5];
    if ((ei_class != 1u && ei_class != 2u) || ei_data != 1u) {
        fprintf(stderr, "rv_cycle_sim: unsupported ELF class/endianness (%u/%u)\n", ei_class, ei_data);
        free(buf);
        return false;
    }

    uint16_t e_machine = rd_le16(buf + 18);
    if (e_machine != 243u) { /* EM_RISCV */
        fprintf(stderr, "rv_cycle_sim: not a RISC-V ELF (e_machine=%u)\n", e_machine);
        free(buf);
        return false;
    }

    bool elf64 = (ei_class == 2u);
    if (elf64 && fsz < 64u) {
        fprintf(stderr, "rv_cycle_sim: truncated ELF64 header\n");
        free(buf);
        return false;
    }

    uint64_t e_entry = elf64 ? rd_le64(buf + 24) : (uint64_t)rd_le32(buf + 24);
    uint64_t e_phoff = elf64 ? rd_le64(buf + 32) : (uint64_t)rd_le32(buf + 28);
    uint32_t e_flags = elf64 ? rd_le32(buf + 48) : rd_le32(buf + 36);
    uint16_t e_phentsize = elf64 ? rd_le16(buf + 54) : rd_le16(buf + 42);
    uint16_t e_phnum = elf64 ? rd_le16(buf + 56) : rd_le16(buf + 44);

            if (req_arch == ARCH_AUTO) {
        if (elf64) {
            cpu->arch = ARCH_RV64;
        } else if ((e_flags & 0x8u) != 0u) { /* EF_RISCV_RVE */
            cpu->arch = ARCH_RV32EC;
        } else if ((e_flags & 0x6u) == 0x2u) { /* EF_RISCV_FLOAT_ABI_SINGLE */
            cpu->arch = ARCH_RV32IMAFC;
        } else if ((e_flags & 0x6u) == 0u && (e_flags & 0x1u) != 0u) { /* RVC soft-float */
            cpu->arch = ARCH_RV32IMAC;
        } else {
            cpu->arch = ARCH_RV32;
        }
    } else {
        if (req_arch == ARCH_RV64 && !elf64) {
            fprintf(stderr, "rv_cycle_sim: --arch=rv64 requires ELF64 binary\n");
            free(buf);
            return false;
        }
        if ((req_arch == ARCH_RV32 || req_arch == ARCH_RV32EC ||
             req_arch == ARCH_RV32IMAC || req_arch == ARCH_RV32IMAFC) && elf64) {
            fprintf(stderr, "rv_cycle_sim: --arch=rv32* requires ELF32 binary\n");
            free(buf);
            return false;
        }
        cpu->arch = req_arch;
    }

    cpu->is_rv64 = (cpu->arch == ARCH_RV64);
    cpu->is_rve  = (cpu->arch == ARCH_RV32EC);
    cpu->has_m   = (cpu->arch != ARCH_RV32EC);
    cpu->has_a   = (cpu->arch != ARCH_RV32EC);
    cpu->has_fd  = (cpu->arch != ARCH_RV32EC && cpu->arch != ARCH_RV32IMAC);
    cpu->has_d   = (cpu->arch == ARCH_RV32 || cpu->arch == ARCH_RV64);

    uint32_t min_phent = elf64 ? 56u : 32u;
    if (e_phnum == 0u || e_phentsize < min_phent ||
        e_phoff > fsz || (uint64_t)e_phnum * (uint64_t)e_phentsize > fsz - e_phoff) {
        fprintf(stderr, "rv_cycle_sim: invalid program header table\n");
        free(buf);
        return false;
    }

    /* Pass 1: find lowest and highest PT_LOAD virtual addresses */
    bool found_load = false;
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_end = 0;

    for (uint16_t i = 0; i < e_phnum; ++i) {
        const uint8_t *ph = buf + e_phoff + (size_t)i * (size_t)e_phentsize;
        uint32_t p_type = rd_le32(ph);
        if (p_type != 1u) { /* PT_LOAD */
            continue;
        }
        uint64_t p_offset = elf64 ? rd_le64(ph + 8)  : (uint64_t)rd_le32(ph + 4);
        uint64_t p_vaddr  = elf64 ? rd_le64(ph + 16) : (uint64_t)rd_le32(ph + 8);
        uint64_t p_filesz = elf64 ? rd_le64(ph + 32) : (uint64_t)rd_le32(ph + 16);
        uint64_t p_memsz  = elf64 ? rd_le64(ph + 40) : (uint64_t)rd_le32(ph + 20);
        if (p_memsz == 0u) {
            continue;
        }
        if (p_filesz > p_memsz || p_offset > fsz || p_filesz > fsz - p_offset) {
            fprintf(stderr, "rv_cycle_sim: corrupt PT_LOAD segment %u\n", (unsigned)i);
            free(buf);
            return false;
        }
        if (p_vaddr < min_vaddr) {
            min_vaddr = p_vaddr;
        }
        if (p_vaddr + p_memsz > max_end) {
            max_end = p_vaddr + p_memsz;
        }
        found_load = true;
    }

    if (!found_load) {
        fprintf(stderr, "rv_cycle_sim: no PT_LOAD segments in '%s'\n", path);
        free(buf);
        return false;
    }

    uint64_t ram_base = min_vaddr & ~UINT64_C(0xFFF);
    uint64_t span = (max_end - ram_base + UINT64_C(0xFFF)) & ~UINT64_C(0xFFF);
    uint64_t ram_size = (span < RV_DEFAULT_RAM_SIZE) ? RV_DEFAULT_RAM_SIZE : span;
    if (ram_size > RV_MAX_RAM_SIZE) {
        fprintf(stderr, "rv_cycle_sim: ELF memory span %" PRIu64 " exceeds limit\n", ram_size);
        free(buf);
        return false;
    }

    cpu->ram = (uint8_t *)calloc(1u, (size_t)ram_size);
    if (!cpu->ram) {
        fprintf(stderr, "rv_cycle_sim: failed to allocate %" PRIu64 " bytes of RAM\n", ram_size);
        free(buf);
        return false;
    }
    cpu->ram_base = ram_base;
    cpu->ram_size = ram_size;

    /* Pass 2: copy PT_LOAD segments into RAM (BSS already zeroed by calloc) */
    for (uint16_t i = 0; i < e_phnum; ++i) {
        const uint8_t *ph = buf + e_phoff + (size_t)i * (size_t)e_phentsize;
        if (rd_le32(ph) != 1u) {
            continue;
        }
        uint64_t p_offset = elf64 ? rd_le64(ph + 8)  : (uint64_t)rd_le32(ph + 4);
        uint64_t p_vaddr  = elf64 ? rd_le64(ph + 16) : (uint64_t)rd_le32(ph + 8);
        uint64_t p_filesz = elf64 ? rd_le64(ph + 32) : (uint64_t)rd_le32(ph + 16);
        uint64_t p_memsz  = elf64 ? rd_le64(ph + 40) : (uint64_t)rd_le32(ph + 20);
        if (p_memsz == 0u) {
            continue;
        }
        if (p_filesz > 0u) {
            memcpy(cpu->ram + (p_vaddr - ram_base), buf + p_offset, (size_t)p_filesz);
        }
    }

    free(buf);
    cpu->pc = mask_xlen(cpu, e_entry);
    return true;
}

/* -------------------------------------------------------------------------- */
/* CLI Entry Point                                                            */
/* -------------------------------------------------------------------------- */

static bool parse_arch(const char *s, rv_arch_t *out) {
    if (strcmp(s, "auto") == 0) { *out = ARCH_AUTO; return true; }
    if (strcmp(s, "rv32ec") == 0) { *out = ARCH_RV32EC; return true; }
    if (strcmp(s, "rv32imac") == 0) { *out = ARCH_RV32IMAC; return true; }
    if (strcmp(s, "rv32imafc") == 0) { *out = ARCH_RV32IMAFC; return true; }
    if (strcmp(s, "rv32") == 0) { *out = ARCH_RV32; return true; }
    if (strcmp(s, "rv64") == 0) { *out = ARCH_RV64; return true; }
    return false;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: rv_cycle_sim [--cycles] [--max-steps N] [--arch=auto|rv32ec|rv32imac|rv32imafc|rv32|rv64] <binary.elf>\n");
}

int main(int argc, char **argv) {
    bool show_cycles = false;
    uint64_t max_steps = RV_DEFAULT_MAX_STEPS;
    rv_arch_t req_arch = ARCH_AUTO;
    const char *elf_path = NULL;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--cycles") == 0) {
            show_cycles = true;
        } else if (strcmp(arg, "--max-steps") == 0) {
            if (i + 1 >= argc) {
                usage();
                return 2;
            }
            max_steps = strtoull(argv[++i], NULL, 0);
        } else if (strncmp(arg, "--max-steps=", 12) == 0) {
            max_steps = strtoull(arg + 12, NULL, 0);
        } else if (strcmp(arg, "--arch") == 0) {
            if (i + 1 >= argc || !parse_arch(argv[++i], &req_arch)) {
                usage();
                return 2;
            }
        } else if (strncmp(arg, "--arch=", 7) == 0) {
            if (!parse_arch(arg + 7, &req_arch)) {
                usage();
                return 2;
            }
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            usage();
            return 0;
        } else if (arg[0] == '-') {
            fprintf(stderr, "rv_cycle_sim: unknown option '%s'\n", arg);
            usage();
            return 2;
        } else {
            elf_path = arg;
        }
    }

    if (!elf_path) {
        usage();
        return 2;
    }

    rv_cpu_t cpu;
    memset(&cpu, 0, sizeof(cpu));

    if (!load_elf(&cpu, elf_path, req_arch)) {
        free(cpu.ram);
        return 2;
    }

    while (!cpu.halted) {
        if (max_steps > 0u && cpu.insns >= max_steps) {
            fprintf(stderr, "rv_cycle_sim: exceeded max steps (%" PRIu64 ") at pc=0x%" PRIx64 "\n",
                    max_steps, cpu.pc);
            cpu.exit_code = 124;
            break;
        }
        rv_step(&cpu);
        uint64_t cur_sp = cpu.x[2];
        if (cur_sp >= cpu.ram_base && cur_sp <= cpu.ram_base + cpu.ram_size) {
            if (cpu.sp_init == 0u) {
                cpu.sp_init = cur_sp;
                cpu.sp_min  = cur_sp;
            } else if (cur_sp < cpu.sp_min) {
                cpu.sp_min = cur_sp;
            }
        }
    }

    fflush(stdout);

    if (show_cycles) {
        double ipc = (cpu.cycle > 0u) ? ((double)cpu.insns / (double)cpu.cycle) : 0.0;
        uint64_t sp_peak = (cpu.sp_init >= cpu.sp_min) ? (cpu.sp_init - cpu.sp_min) : 0u;
        fprintf(stderr,
                "CYCLES=%" PRIu64 " INSNS=%" PRIu64 " IPC=%.2f STALLS=%" PRIu64 " BR_PEN=%" PRIu64 " STACK_PEAK=%" PRIu64 "\n",
                cpu.cycle, cpu.insns, ipc, cpu.stalls, cpu.br_pen, sp_peak);
    }

    free(cpu.ram);
    return cpu.exit_code & 0xFF;
}

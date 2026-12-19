/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Zero-dependency C99 cycle-accurate in-order RISC-V simulator supporting
 * RV32EC, RV32IMAFD, RV64IMAFD (RV64GC), and RV64GCV (RVV 1.0, VLEN=128) ELFs.
 *
 * Pipeline model: classic 5-stage in-order RISC-V core (SiFive E21 / U54 / Rocket /
 * P270 / AndesCore NX27V / XuanTie C908-style 128-bit vector datapath) with
 * per-register ready-cycle scoreboard, load-use hazard stalls, pipelined
 * multiplier, iterative integer/FP/vector dividers, and branch penalties.
 *
 * Usage:
 *   rv_cycle_sim [--cycles] [--max-steps N] [--arch=auto|rv32ec|rv32imac|rv32imafc|rv32|rv64|rv64gcv] <binary.elf>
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

#define RVV_VLEN              128u
#define RVV_VLENB             16u

typedef enum {
    ARCH_AUTO = 0,
    ARCH_RV32EC,
    ARCH_RV32IMAC,
    ARCH_RV32IMAFC,
    ARCH_RV32,
    ARCH_RV64,
    ARCH_RV64GCV
} rv_arch_t;

typedef struct {
    rv_arch_t arch;
    bool is_rv64;
    bool is_rve;
    bool has_m;
    bool has_a;
    bool has_fd;
    bool has_d;
    bool has_v;

    uint64_t x[32];
    uint64_t f[32];
    uint8_t  v[32][RVV_VLENB];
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

    /* RVV 1.0 CSRs */
    uint64_t vl;
    uint64_t vtype;
    uint64_t vstart;
    uint32_t vxsat;
    uint32_t vxrm;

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
    uint64_t vreg_ready[32];
    uint64_t div_ready;
    uint64_t fdiv_ready;
    uint64_t vdiv_ready;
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
        case 0x008u: /* vstart */
            if (!cpu->has_v) return false;
            *val = cpu->vstart;
            return true;
        case 0x009u: /* vxsat */
            if (!cpu->has_v) return false;
            *val = cpu->vxsat & 1u;
            return true;
        case 0x00Au: /* vxrm */
            if (!cpu->has_v) return false;
            *val = cpu->vxrm & 3u;
            return true;
        case 0x00Fu: /* vcsr */
            if (!cpu->has_v) return false;
            *val = ((cpu->vxrm & 3u) << 1) | (cpu->vxsat & 1u);
            return true;
        case 0x300u: *val = cpu->mstatus; return true;
        case 0x301u: /* misa */
            if (cpu->is_rv64) {
                *val = (UINT64_C(2) << 62) | (1u << 0) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 12)
                     | (cpu->has_v ? (UINT64_C(1) << 21) : UINT64_C(0));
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
        case 0xC20u: /* vl */
            if (!cpu->has_v) return false;
            *val = cpu->vl;
            return true;
        case 0xC21u: /* vtype */
            if (!cpu->has_v) return false;
            *val = cpu->vtype;
            return true;
        case 0xC22u: /* vlenb */
            if (!cpu->has_v) return false;
            *val = RVV_VLENB;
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
        case 0x008u: /* vstart */
            if (!cpu->has_v) return false;
            cpu->vstart = val & 0xFFFFu;
            return true;
        case 0x009u: /* vxsat */
            if (!cpu->has_v) return false;
            cpu->vxsat = (uint32_t)val & 1u;
            return true;
        case 0x00Au: /* vxrm */
            if (!cpu->has_v) return false;
            cpu->vxrm = (uint32_t)val & 3u;
            return true;
        case 0x00Fu: /* vcsr */
            if (!cpu->has_v) return false;
            cpu->vxsat = (uint32_t)val & 1u;
            cpu->vxrm  = ((uint32_t)val >> 1) & 3u;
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
/* RVV 1.0 Vector Execution Engine (VLEN=128, DLEN=128, SEW=8/16/32/64)       */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint32_t sew;
    uint32_t lmul_x8;
    uint32_t vlmax;
    bool vill;
} rvv_cfg_t;

static void rvv_unimpl(rv_cpu_t *cpu, uint32_t insn) {
    fprintf(stderr,
            "rv_cycle_sim: unimplemented RVV insn 0x%08" PRIx32
            " (opcode=0x%02x funct3=%u funct6=0x%02x vm=%u rs1=%u vs2=%u vd=%u) at pc=0x%" PRIx64 "\n",
            insn, (unsigned)(insn & 0x7Fu), (unsigned)((insn >> 12) & 7u),
            (unsigned)((insn >> 26) & 0x3Fu), (unsigned)((insn >> 25) & 1u),
            (unsigned)((insn >> 15) & 31u), (unsigned)((insn >> 20) & 31u),
            (unsigned)((insn >> 7) & 31u), cpu->pc);
    cpu->halted = true;
    cpu->exit_code = 133;
}

static rvv_cfg_t rvv_decode_vtype(uint64_t vtype) {
    rvv_cfg_t cfg;
    cfg.sew = 0u;
    cfg.lmul_x8 = 0u;
    cfg.vlmax = 0u;
    cfg.vill = true;
    if ((vtype >> 63) != 0u || (vtype & ~UINT64_C(0xFF)) != 0u) {
        return cfg;
    }
    static const uint32_t lmul_tbl[8] = {8u, 16u, 32u, 64u, 0u, 1u, 2u, 4u};
    static const uint32_t sew_tbl[8]  = {8u, 16u, 32u, 64u, 0u, 0u, 0u, 0u};
    uint32_t lmul_x8 = lmul_tbl[vtype & 7u];
    uint32_t sew = sew_tbl[(vtype >> 3) & 7u];
    if (lmul_x8 == 0u || sew == 0u || sew > 8u * lmul_x8) {
        return cfg;
    }
    cfg.sew = sew;
    cfg.lmul_x8 = lmul_x8;
    cfg.vlmax = (16u * lmul_x8) / sew;
    cfg.vill = false;
    return cfg;
}

static inline uint32_t rvv_nregs(uint32_t emul_x8) {
    uint32_t n = (emul_x8 + 7u) / 8u;
    return (n < 1u) ? 1u : n;
}

static inline uint64_t rvv_sew_mask(uint32_t sew) {
    return (sew >= 64u) ? UINT64_MAX : ((UINT64_C(1) << sew) - 1u);
}

static inline int64_t rvv_sext(uint64_t val, uint32_t sew) {
    return (sew >= 64u) ? (int64_t)val : sext_bits(val, sew);
}

static inline void stall_vreg(rv_cpu_t *cpu, uint32_t reg, uint32_t nregs) {
    for (uint32_t r = 0u; r < nregs; ++r) {
        stall_until(cpu, cpu->vreg_ready[(reg + r) & 31u]);
    }
}

static inline void set_vreg_ready(rv_cpu_t *cpu, uint32_t reg, uint32_t nregs, uint64_t lat) {
    for (uint32_t r = 0u; r < nregs; ++r) {
        cpu->vreg_ready[(reg + r) & 31u] = cpu->cycle + lat;
    }
}

static inline void rvv_charge_beats(rv_cpu_t *cpu, uint32_t beats) {
    if (beats > 1u) {
        cpu->cycle += (uint64_t)(beats - 1u);
    }
}

static inline uint64_t rvv_get_elem(const uint8_t v[32][RVV_VLENB], uint32_t reg,
                                    uint32_t idx, uint32_t eew) {
    uint32_t eb = eew / 8u;
    uint32_t boff = idx * eb;
    uint32_t r = (reg + boff / RVV_VLENB) & 31u;
    uint32_t o = boff % RVV_VLENB;
    const uint8_t *p = &v[r][o];
    switch (eb) {
        case 1u: return p[0];
        case 2u: return rd_le16(p);
        case 4u: return rd_le32(p);
        case 8u: return rd_le64(p);
        default: return 0u;
    }
}

static inline void rvv_set_elem(uint8_t buf[8][RVV_VLENB], uint32_t idx,
                                uint32_t eew, uint64_t val) {
    uint32_t eb = eew / 8u;
    uint32_t boff = idx * eb;
    uint32_t r = (boff / RVV_VLENB) & 7u;
    uint32_t o = boff % RVV_VLENB;
    uint8_t *p = &buf[r][o];
    switch (eb) {
        case 1u: p[0] = (uint8_t)(val & 0xFFu); break;
        case 2u: wr_le16(p, (uint16_t)(val & 0xFFFFu)); break;
        case 4u: wr_le32(p, (uint32_t)(val & UINT32_C(0xFFFFFFFF))); break;
        case 8u: wr_le64(p, val); break;
        default: break;
    }
}

static inline uint32_t rvv_get_mask(const uint8_t v[32][RVV_VLENB], uint32_t reg, uint32_t idx) {
    return ((uint32_t)v[reg & 31u][idx >> 3] >> (idx & 7u)) & 1u;
}

static inline void rvv_set_mask_buf(uint8_t buf[RVV_VLENB], uint32_t idx, uint32_t bit) {
    uint8_t m = (uint8_t)(1u << (idx & 7u));
    if (bit != 0u) {
        buf[idx >> 3] |= m;
    } else {
        buf[idx >> 3] &= (uint8_t)~m;
    }
}

static inline bool rvv_active(const rv_cpu_t *cpu, uint32_t vm, uint32_t idx) {
    return vm != 0u || rvv_get_mask(cpu->v, 0u, idx) != 0u;
}

static inline void rvv_load_dst_buf(uint8_t buf[8][RVV_VLENB], const rv_cpu_t *cpu,
                                    uint32_t vd, uint32_t nregs) {
    for (uint32_t r = 0u; r < nregs; ++r) {
        memcpy(buf[r], cpu->v[(vd + r) & 31u], RVV_VLENB);
    }
}

static inline void rvv_store_dst_buf(rv_cpu_t *cpu, uint32_t vd,
                                     const uint8_t buf[8][RVV_VLENB], uint32_t nregs) {
    for (uint32_t r = 0u; r < nregs; ++r) {
        memcpy(cpu->v[(vd + r) & 31u], buf[r], RVV_VLENB);
    }
}

static inline uint64_t rvv_vxrm_inc(uint32_t vxrm, uint64_t round_bit, bool sticky, uint64_t lsb) {
    switch (vxrm & 3u) {
        case 0u: return round_bit;                                      /* rnu */
        case 1u: return (round_bit != 0u && (sticky || lsb != 0u)) ? 1u : 0u; /* rne */
        case 2u: return 0u;                                             /* rdn */
        case 3u: return (lsb == 0u && (round_bit != 0u || sticky)) ? 1u : 0u; /* rod */
        default: return 0u;
    }
}

static uint64_t rvv_round_shr_u(uint64_t v, uint32_t d, uint32_t vxrm) {
    if (d == 0u) {
        return v;
    }
    if (d >= 64u) {
        uint64_t rb = (d == 64u) ? (v >> 63) : 0u;
        bool st = (d == 64u) ? ((v & (UINT64_MAX >> 1)) != 0u) : (v != 0u);
        return rvv_vxrm_inc(vxrm, rb, st, 0u);
    }
    uint64_t q = v >> d;
    uint64_t rb = (v >> (d - 1u)) & 1u;
    bool st = (d > 1u) && ((v & ((UINT64_C(1) << (d - 1u)) - 1u)) != 0u);
    return q + rvv_vxrm_inc(vxrm, rb, st, q & 1u);
}

static int64_t rvv_round_shr_s(int64_t sv, uint32_t d, uint32_t vxrm) {
    if (d == 0u) {
        return sv;
    }
    uint64_t v = (uint64_t)sv;
    if (d >= 64u) {
        int64_t q = (sv < 0) ? -1 : 0;
        uint64_t rb = (d == 64u) ? (v >> 63) : (uint64_t)(sv < 0 ? 1u : 0u);
        bool st = (d == 64u) ? ((v & (UINT64_MAX >> 1)) != 0u) : (v != 0u);
        return (int64_t)((uint64_t)q + rvv_vxrm_inc(vxrm, rb, st, (uint64_t)q & 1u));
    }
    int64_t q = sv >> d;
    uint64_t rb = (v >> (d - 1u)) & 1u;
    bool st = (d > 1u) && ((v & ((UINT64_C(1) << (d - 1u)) - 1u)) != 0u);
    return (int64_t)((uint64_t)q + rvv_vxrm_inc(vxrm, rb, st, (uint64_t)q & 1u));
}

static uint64_t rvv_sat_u(uint64_t v, uint32_t sew, uint32_t *vxsat) {
    uint64_t max_u = rvv_sew_mask(sew);
    if (v > max_u) {
        *vxsat = 1u;
        return max_u;
    }
    return v;
}

static uint64_t rvv_sat_s(int64_t v, uint32_t sew, uint32_t *vxsat) {
    int64_t max_s = (int64_t)((UINT64_C(1) << (sew - 1u)) - 1u);
    int64_t min_s = -max_s - 1;
    if (v > max_s) {
        *vxsat = 1u;
        return (uint64_t)max_s;
    }
    if (v < min_s) {
        *vxsat = 1u;
        return (uint64_t)min_s;
    }
    return (uint64_t)v;
}

static uint64_t rvv_vsmul(uint64_t ua, uint64_t ub, uint32_t sew, uint32_t vxrm, uint32_t *vxsat) {
    int64_t sa = rvv_sext(ua, sew);
    int64_t sb = rvv_sext(ub, sew);
    int64_t min_s = -(int64_t)((UINT64_C(1) << (sew - 1u)) - 1u) - 1;
    int64_t max_s = (int64_t)((UINT64_C(1) << (sew - 1u)) - 1u);
    if (sa == min_s && sb == min_s) {
        *vxsat = 1u;
        return (uint64_t)max_s;
    }
    if (sew < 64u) {
        int64_t p = sa * sb;
        return (uint64_t)rvv_round_shr_s(p, sew - 1u, vxrm);
    }
    uint64_t lo = ua * ub;
    uint64_t hi = mulh64(ua, ub);
    uint64_t q = (hi << 1) | (lo >> 63);
    uint64_t rb = (lo >> 62) & 1u;
    bool st = (lo & ((UINT64_C(1) << 62) - 1u)) != 0u;
    return q + rvv_vxrm_inc(vxrm, rb, st, q & 1u);
}

static uint64_t rvv_fcvt_f64_to_int_w(uint64_t d_bits, bool is_signed, uint32_t bits, uint32_t rm) {
    if (bits == 64u) {
        return fcvt_f64_to_int(d_bits, is_signed, true, rm);
    }
    if (bits == 32u) {
        return fcvt_f64_to_int(d_bits, is_signed, false, rm) & UINT64_C(0xFFFFFFFF);
    }
    uint64_t v64 = fcvt_f64_to_int(d_bits, is_signed, true, rm);
    if (is_signed) {
        int64_t s = (int64_t)v64;
        int64_t max_s = (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
        int64_t min_s = -max_s - 1;
        if (s > max_s) s = max_s;
        if (s < min_s) s = min_s;
        return (uint64_t)s & rvv_sew_mask(bits);
    }
    uint64_t max_u = rvv_sew_mask(bits);
    return (v64 > max_u) ? max_u : v64;
}

static uint32_t rvv_f64_to_f32_rod(uint64_t u) {
    if (f64_is_nan(u)) return F32_QNAN;
    uint32_t sign = (uint32_t)((u >> 32) & UINT32_C(0x80000000));
    if (f64_is_inf(u)) return sign | UINT32_C(0x7F800000);
    if (f64_is_zero(u)) return sign;
    double d = u64_to_f64(u);
    double ad = (d < 0.0) ? -d : d;
    if (ad > (double)u32_to_f32(UINT32_C(0x7F7FFFFF))) {
        return sign | UINT32_C(0x7F7FFFFF);
    }
    float f = (float)ad;
    uint32_t fu = f32_to_u32(f);
    double back = (double)f;
    if (back != ad) {
        if (back > ad && fu > 0u) {
            fu -= 1u;
        }
        fu |= 1u;
    }
    return sign | fu;
}

static uint32_t rvv_f32_rec7(uint32_t u, uint32_t rm) {
    if (f32_is_nan(u)) return F32_QNAN;
    uint32_t sign = u & UINT32_C(0x80000000);
    if (f32_is_zero(u)) return sign | UINT32_C(0x7F800000);
    if (f32_is_inf(u)) return sign;
    int32_t exp_bits = (int32_t)((u >> 23) & 0xFFu);
    uint32_t mant = u & UINT32_C(0x007FFFFF);
    int32_t e = exp_bits - 127;
    if (exp_bits == 0) {
        e = -126;
        while ((mant & UINT32_C(0x00800000)) == 0u) {
            mant <<= 1;
            e--;
        }
        mant &= UINT32_C(0x007FFFFF);
    }
    uint32_t idx = mant >> 16;
    double sig_in = 1.0 + ((double)idx + 0.5) / 128.0;
    double val = 2.0 / sig_in;
    uint32_t out_sig7 = (uint32_t)((val - 1.0) * 128.0);
    if (out_sig7 > 127u) out_sig7 = 127u;
    int32_t out_e = -e - 1;
    if (out_e > 127) {
        bool trunc = (rm == 1u) || (rm == 2u && sign == 0u) || (rm == 3u && sign != 0u);
        return sign | (trunc ? UINT32_C(0x7F7FFFFF) : UINT32_C(0x7F800000));
    }
    if (out_e >= -126) {
        return sign | ((uint32_t)(out_e + 127) << 23) | (out_sig7 << 16);
    }
    if (out_e == -127) {
        return sign | ((0x80u | out_sig7) << 15);
    }
    if (out_e == -128) {
        return sign | ((0x80u | out_sig7) << 14);
    }
    return sign;
}

static uint64_t rvv_f64_rec7(uint64_t u, uint32_t rm) {
    if (f64_is_nan(u)) return F64_QNAN;
    uint64_t sign = u & UINT64_C(0x8000000000000000);
    if (f64_is_zero(u)) return sign | UINT64_C(0x7FF0000000000000);
    if (f64_is_inf(u)) return sign;
    int32_t exp_bits = (int32_t)((u >> 52) & 0x7FFu);
    uint64_t mant = u & UINT64_C(0x000FFFFFFFFFFFFF);
    int32_t e = exp_bits - 1023;
    if (exp_bits == 0) {
        e = -1022;
        while ((mant & (UINT64_C(1) << 52)) == 0u) {
            mant <<= 1;
            e--;
        }
        mant &= UINT64_C(0x000FFFFFFFFFFFFF);
    }
    uint32_t idx = (uint32_t)(mant >> 45);
    double sig_in = 1.0 + ((double)idx + 0.5) / 128.0;
    double val = 2.0 / sig_in;
    uint64_t out_sig7 = (uint64_t)((val - 1.0) * 128.0);
    if (out_sig7 > 127u) out_sig7 = 127u;
    int32_t out_e = -e - 1;
    if (out_e > 1023) {
        bool trunc = (rm == 1u) || (rm == 2u && sign == 0u) || (rm == 3u && sign != 0u);
        return sign | (trunc ? UINT64_C(0x7FEFFFFFFFFFFFFF) : UINT64_C(0x7FF0000000000000));
    }
    if (out_e >= -1022) {
        return sign | ((uint64_t)(out_e + 1023) << 52) | (out_sig7 << 45);
    }
    if (out_e == -1023) {
        return sign | ((UINT64_C(0x80) | out_sig7) << 44);
    }
    if (out_e == -1024) {
        return sign | ((UINT64_C(0x80) | out_sig7) << 43);
    }
    return sign;
}

static uint32_t rvv_f32_rsqrt7(uint32_t u) {
    if (f32_is_nan(u)) return F32_QNAN;
    uint32_t sign = u & UINT32_C(0x80000000);
    if (f32_is_zero(u)) return sign | UINT32_C(0x7F800000);
    if (sign != 0u) return F32_QNAN;
    if (f32_is_inf(u)) return 0u;
    int32_t exp_bits = (int32_t)((u >> 23) & 0xFFu);
    uint32_t mant = u & UINT32_C(0x007FFFFF);
    int32_t e = exp_bits - 127;
    if (exp_bits == 0) {
        e = -126;
        while ((mant & UINT32_C(0x00800000)) == 0u) {
            mant <<= 1;
            e--;
        }
        mant &= UINT32_C(0x007FFFFF);
    }
    uint32_t m6 = mant >> 17;
    double x = ((e & 1) != 0) ? (2.0 + ((double)m6 + 0.5) / 32.0)
                              : (1.0 + ((double)m6 + 0.5) / 64.0);
    double rt = u64_to_f64(f64_sqrt_u64(f64_to_u64(x)));
    double val = 2.0 / rt;
    uint32_t out_sig7 = (uint32_t)((val - 1.0) * 128.0);
    if (out_sig7 > 127u) out_sig7 = 127u;
    int32_t out_e = -(e >= 0 ? (e / 2) : ((e - 1) / 2)) - 1;
    return ((uint32_t)(out_e + 127) << 23) | (out_sig7 << 16);
}

static uint64_t rvv_f64_rsqrt7(uint64_t u) {
    if (f64_is_nan(u)) return F64_QNAN;
    uint64_t sign = u & UINT64_C(0x8000000000000000);
    if (f64_is_zero(u)) return sign | UINT64_C(0x7FF0000000000000);
    if (sign != 0u) return F64_QNAN;
    if (f64_is_inf(u)) return 0u;
    int32_t exp_bits = (int32_t)((u >> 52) & 0x7FFu);
    uint64_t mant = u & UINT64_C(0x000FFFFFFFFFFFFF);
    int32_t e = exp_bits - 1023;
    if (exp_bits == 0) {
        e = -1022;
        while ((mant & (UINT64_C(1) << 52)) == 0u) {
            mant <<= 1;
            e--;
        }
        mant &= UINT64_C(0x000FFFFFFFFFFFFF);
    }
    uint32_t m6 = (uint32_t)(mant >> 46);
    double x = ((e & 1) != 0) ? (2.0 + ((double)m6 + 0.5) / 32.0)
                              : (1.0 + ((double)m6 + 0.5) / 64.0);
    double rt = u64_to_f64(f64_sqrt_u64(f64_to_u64(x)));
    double val = 2.0 / rt;
    uint64_t out_sig7 = (uint64_t)((val - 1.0) * 128.0);
    if (out_sig7 > 127u) out_sig7 = 127u;
    int32_t out_e = -(e >= 0 ? (e / 2) : ((e - 1) / 2)) - 1;
    return ((uint64_t)(out_e + 1023) << 52) | (out_sig7 << 45);
}

static void rvv_exec_vset(rv_cpu_t *cpu, uint32_t insn, uint64_t next_pc) {
    uint32_t rd  = (insn >> 7) & 31u;
    uint32_t rs1 = (insn >> 15) & 31u;
    uint32_t rs2 = (insn >> 20) & 31u;
    uint64_t new_vtype = 0u;
    uint64_t avl = 0u;
    bool keep_vl = false;
    bool set_max = false;

    if ((insn >> 31) == 0u) {
        /* vsetvli */
        new_vtype = (uint64_t)((insn >> 20) & 0x7FFu);
        if (rs1 != 0u) {
            stall_gpr(cpu, rs1);
            avl = cpu->x[rs1];
        } else if (rd != 0u) {
            set_max = true;
        } else {
            keep_vl = true;
        }
    } else if (((insn >> 30) & 3u) == 3u) {
        /* vsetivli */
        new_vtype = (uint64_t)((insn >> 20) & 0x3FFu);
        avl = (uint64_t)rs1;
    } else if ((insn >> 25) == 0x40u) {
        /* vsetvl */
        stall_gpr(cpu, rs2);
        new_vtype = cpu->x[rs2];
        if (rs1 != 0u) {
            stall_gpr(cpu, rs1);
            avl = cpu->x[rs1];
        } else if (rd != 0u) {
            set_max = true;
        } else {
            keep_vl = true;
        }
    } else {
        rvv_unimpl(cpu, insn);
        return;
    }

    rvv_cfg_t old_cfg = rvv_decode_vtype(cpu->vtype);
    rvv_cfg_t cfg = rvv_decode_vtype(new_vtype);
    if (cfg.vill || (keep_vl && (old_cfg.vill || old_cfg.vlmax != cfg.vlmax))) {
        cpu->vtype = UINT64_C(1) << 63;
        cpu->vl = 0u;
    } else {
        cpu->vtype = new_vtype;
        if (set_max) {
            cpu->vl = cfg.vlmax;
        } else if (keep_vl) {
            /* preserve cpu->vl */
        } else {
            cpu->vl = (avl <= (uint64_t)cfg.vlmax) ? avl : (uint64_t)cfg.vlmax;
        }
    }
    cpu->vstart = 0u;
    write_gpr(cpu, rd, cpu->vl);
    set_gpr_ready(cpu, rd, 1u);
    cpu->pc = next_pc;
}

static void rvv_exec_load_store(rv_cpu_t *cpu, uint32_t insn, bool is_store, uint64_t next_pc) {
    uint32_t vd_vs3 = (insn >> 7) & 31u;
    uint32_t width  = (insn >> 12) & 7u;
    uint32_t rs1    = (insn >> 15) & 31u;
    uint32_t rs2    = (insn >> 20) & 31u;
    uint32_t vm     = (insn >> 25) & 1u;
    uint32_t mop    = (insn >> 26) & 3u;
    uint32_t mew    = (insn >> 28) & 1u;
    uint32_t nf     = (insn >> 29) & 7u;

    uint32_t enc_eew = 0u;
    switch (width) {
        case 0u: enc_eew = 8u;  break;
        case 5u: enc_eew = 16u; break;
        case 6u: enc_eew = 32u; break;
        case 7u: enc_eew = 64u; break;
        default: rvv_unimpl(cpu, insn); return;
    }
    if (mew != 0u) {
        rvv_unimpl(cpu, insn);
        return;
    }

    stall_gpr(cpu, rs1);
    uint64_t base = cpu->x[rs1];

    /* Whole-register load/store: mop=0, lumop/sumop=0x08, vm=1 */
    if (mop == 0u && rs2 == 0x08u) {
        uint32_t nregs = nf + 1u;
        if (vm == 0u || (nregs != 1u && nregs != 2u && nregs != 4u && nregs != 8u)) {
            rvv_unimpl(cpu, insn);
            return;
        }
        uint32_t total_bytes = nregs * RVV_VLENB;
        uint32_t start_byte = (uint32_t)cpu->vstart * (enc_eew / 8u);
        if (is_store) {
            stall_vreg(cpu, vd_vs3, nregs);
            for (uint32_t b = start_byte; b < total_bytes; ++b) {
                uint32_t r = (vd_vs3 + b / RVV_VLENB) & 31u;
                uint32_t o = b % RVV_VLENB;
                if (!mem_write(cpu, base + b, 1u, cpu->v[r][o])) {
                    take_trap(cpu, 7u, base + b);
                    return;
                }
            }
            rvv_charge_beats(cpu, nregs);
        } else {
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd_vs3, nregs);
            for (uint32_t b = start_byte; b < total_bytes; ++b) {
                uint64_t raw = 0u;
                if (!mem_read(cpu, base + b, 1u, &raw)) {
                    take_trap(cpu, 5u, base + b);
                    return;
                }
                tmp[b / RVV_VLENB][b % RVV_VLENB] = (uint8_t)raw;
            }
            rvv_store_dst_buf(cpu, vd_vs3, tmp, nregs);
            rvv_charge_beats(cpu, nregs);
            set_vreg_ready(cpu, vd_vs3, nregs, 3u);
        }
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Mask load/store: mop=0, lumop/sumop=0x0B, width=0 (EEW=8), nf=0, vm=1 */
    if (mop == 0u && rs2 == 0x0Bu) {
        if (enc_eew != 8u || nf != 0u || vm == 0u) {
            rvv_unimpl(cpu, insn);
            return;
        }
        uint32_t evl = (uint32_t)((cpu->vl + 7u) / 8u);
        uint32_t i0 = (uint32_t)cpu->vstart;
        if (is_store) {
            stall_vreg(cpu, vd_vs3, 1u);
            for (uint32_t i = i0; i < evl; ++i) {
                if (!mem_write(cpu, base + i, 1u, cpu->v[vd_vs3][i])) {
                    take_trap(cpu, 7u, base + i);
                    return;
                }
            }
        } else {
            for (uint32_t i = i0; i < evl; ++i) {
                uint64_t raw = 0u;
                if (!mem_read(cpu, base + i, 1u, &raw)) {
                    take_trap(cpu, 5u, base + i);
                    return;
                }
                cpu->v[vd_vs3][i] = (uint8_t)raw;
            }
            set_vreg_ready(cpu, vd_vs3, 1u, 3u);
        }
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    rvv_cfg_t cfg = rvv_decode_vtype(cpu->vtype);
    if (cfg.vill) {
        take_trap(cpu, 2u, insn);
        return;
    }

    bool is_indexed = (mop == 1u || mop == 3u);
    bool is_strided = (mop == 2u);
    bool is_ff = (mop == 0u && !is_store && rs2 == 0x10u);
    if (mop == 0u && rs2 != 0x00u && !is_ff) {
        rvv_unimpl(cpu, insn);
        return;
    }

    uint32_t data_eew = is_indexed ? cfg.sew : enc_eew;
    uint32_t data_eb  = data_eew / 8u;
    uint32_t data_emul_x8 = is_indexed ? cfg.lmul_x8 : ((enc_eew * cfg.lmul_x8) / cfg.sew);
    if (data_emul_x8 == 0u || data_emul_x8 > 64u) {
        take_trap(cpu, 2u, insn);
        return;
    }
    uint32_t data_nregs = rvv_nregs(data_emul_x8);
    uint32_t nfields = nf + 1u;
    if (data_nregs * nfields > 8u) {
        take_trap(cpu, 2u, insn);
        return;
    }

    uint32_t idx_eew = enc_eew;
    uint32_t idx_nregs = 1u;
    if (is_indexed) {
        uint32_t idx_emul_x8 = (idx_eew * cfg.lmul_x8) / cfg.sew;
        if (idx_emul_x8 == 0u || idx_emul_x8 > 64u) {
            take_trap(cpu, 2u, insn);
            return;
        }
        idx_nregs = rvv_nregs(idx_emul_x8);
        stall_vreg(cpu, rs2, idx_nregs);
    } else if (is_strided) {
        stall_gpr(cpu, rs2);
    }
    if (vm == 0u) {
        stall_vreg(cpu, 0u, 1u);
    }

    uint64_t stride = is_strided ? cpu->x[rs2] : 0u;
    uint32_t vl = (uint32_t)cpu->vl;
    uint32_t i0 = (uint32_t)cpu->vstart;

    if (is_store) {
        for (uint32_t f = 0u; f < nfields; ++f) {
            stall_vreg(cpu, (vd_vs3 + f * data_nregs) & 31u, data_nregs);
        }
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) {
                continue;
            }
            uint64_t eaddr;
            if (is_indexed) {
                eaddr = base + rvv_get_elem(cpu->v, rs2, i, idx_eew);
            } else if (is_strided) {
                eaddr = base + (uint64_t)i * stride;
            } else {
                eaddr = base + (uint64_t)i * (uint64_t)nfields * (uint64_t)data_eb;
            }
            for (uint32_t f = 0u; f < nfields; ++f) {
                uint32_t sreg = (vd_vs3 + f * data_nregs) & 31u;
                uint64_t val = rvv_get_elem(cpu->v, sreg, i, data_eew);
                uint64_t a = eaddr + (uint64_t)f * (uint64_t)data_eb;
                if (!mem_write(cpu, a, data_eb, val)) {
                    take_trap(cpu, 7u, a);
                    return;
                }
            }
        }
        rvv_charge_beats(cpu, data_nregs * nfields);
    } else {
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd_vs3, data_nregs * nfields);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) {
                continue;
            }
            uint64_t eaddr;
            if (is_indexed) {
                eaddr = base + rvv_get_elem(cpu->v, rs2, i, idx_eew);
            } else if (is_strided) {
                eaddr = base + (uint64_t)i * stride;
            } else {
                eaddr = base + (uint64_t)i * (uint64_t)nfields * (uint64_t)data_eb;
            }
            bool ff_stop = false;
            for (uint32_t f = 0u; f < nfields; ++f) {
                uint64_t raw = 0u;
                uint64_t a = eaddr + (uint64_t)f * (uint64_t)data_eb;
                if (!mem_read(cpu, a, data_eb, &raw)) {
                    if (is_ff && i > 0u) {
                        cpu->vl = (uint64_t)i;
                        ff_stop = true;
                        break;
                    }
                    take_trap(cpu, 5u, a);
                    return;
                }
                uint32_t boff = i * data_eb;
                uint32_t r = f * data_nregs + (boff / RVV_VLENB);
                uint32_t o = boff % RVV_VLENB;
                uint8_t *p = &tmp[r & 7u][o];
                switch (data_eb) {
                    case 1u: p[0] = (uint8_t)(raw & 0xFFu); break;
                    case 2u: wr_le16(p, (uint16_t)(raw & 0xFFFFu)); break;
                    case 4u: wr_le32(p, (uint32_t)(raw & UINT32_C(0xFFFFFFFF))); break;
                    case 8u: wr_le64(p, raw); break;
                    default: break;
                }
            }
            if (ff_stop) {
                break;
            }
        }
        rvv_store_dst_buf(cpu, vd_vs3, tmp, data_nregs * nfields);
        rvv_charge_beats(cpu, data_nregs * nfields);
        set_vreg_ready(cpu, vd_vs3, data_nregs * nfields, 3u);
    }

    cpu->vstart = 0u;
    cpu->pc = next_pc;
}

static void rvv_exec_op_iv(rv_cpu_t *cpu, uint32_t insn, uint64_t next_pc) {
    uint32_t vd     = (insn >> 7) & 31u;
    uint32_t funct3 = (insn >> 12) & 7u; /* 0=OPIVV, 3=OPIVI, 4=OPIVX */
    uint32_t rs1    = (insn >> 15) & 31u;
    uint32_t vs2    = (insn >> 20) & 31u;
    uint32_t vm     = (insn >> 25) & 1u;
    uint32_t funct6 = (insn >> 26) & 0x3Fu;

    /* Whole register move: vmv<nr>r.v (OPIVI, funct6=0x27, vm=1) */
    if (funct3 == 3u && funct6 == 0x27u && vm == 1u) {
        uint32_t nr = (rs1 & 7u) + 1u;
        if (nr != 1u && nr != 2u && nr != 4u && nr != 8u) {
            rvv_unimpl(cpu, insn);
            return;
        }
        stall_vreg(cpu, vs2, nr);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vs2, nr);
        rvv_store_dst_buf(cpu, vd, tmp, nr);
        rvv_charge_beats(cpu, nr);
        set_vreg_ready(cpu, vd, nr, 1u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    rvv_cfg_t cfg = rvv_decode_vtype(cpu->vtype);
    if (cfg.vill) {
        take_trap(cpu, 2u, insn);
        return;
    }
    uint32_t sew = cfg.sew;
    uint32_t nregs = rvv_nregs(cfg.lmul_x8);
    uint32_t vl = (uint32_t)cpu->vl;
    uint32_t i0 = (uint32_t)cpu->vstart;
    uint64_t smask = rvv_sew_mask(sew);

    /* Widening integer reductions: vwredsumu.vs (0x30) / vwredsum.vs (0x31) */
    if (funct3 == 0u && (funct6 == 0x30u || funct6 == 0x31u)) {
        if (sew >= 64u) { take_trap(cpu, 2u, insn); return; }
        uint32_t wsew = sew * 2u;
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, 1u);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        if (vl > 0u) {
            uint64_t acc = rvv_get_elem(cpu->v, rs1, 0u, wsew);
            for (uint32_t i = 0u; i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                uint64_t e = rvv_get_elem(cpu->v, vs2, i, sew);
                if (funct6 == 0x31u) acc += (uint64_t)rvv_sext(e, sew);
                else acc += e;
            }
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd, 1u);
            rvv_set_elem(tmp, 0u, wsew, acc & rvv_sew_mask(wsew));
            rvv_store_dst_buf(cpu, vd, tmp, 1u);
        }
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 4u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Narrowing shifts & clips: vnsrl(0x2C), vnsra(0x2D), vnclipu(0x2E), vnclip(0x2F) */
    if (funct6 >= 0x2Cu && funct6 <= 0x2Fu) {
        if (sew >= 64u || cfg.lmul_x8 * 2u > 64u) { take_trap(cpu, 2u, insn); return; }
        uint32_t wsew = sew * 2u;
        uint32_t wnregs = rvv_nregs(cfg.lmul_x8 * 2u);
        stall_vreg(cpu, vs2, wnregs);
        if (funct3 == 0u) stall_vreg(cpu, rs1, nregs);
        else if (funct3 == 4u) stall_gpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t a = rvv_get_elem(cpu->v, vs2, i, wsew);
            uint64_t b = (funct3 == 0u) ? rvv_get_elem(cpu->v, rs1, i, sew)
                       : (funct3 == 4u) ? cpu->x[rs1] : (uint64_t)rs1;
            uint32_t sh = (uint32_t)(b & (wsew - 1u));
            uint64_t res = 0u;
            if (funct6 == 0x2Cu) {
                res = (a >> sh) & smask;
            } else if (funct6 == 0x2Du) {
                res = (uint64_t)(rvv_sext(a, wsew) >> sh) & smask;
            } else if (funct6 == 0x2Eu) {
                res = rvv_sat_u(rvv_round_shr_u(a, sh, cpu->vxrm), sew, &cpu->vxsat);
            } else {
                res = rvv_sat_s(rvv_round_shr_s(rvv_sext(a, wsew), sh, cpu->vxrm), sew, &cpu->vxsat);
            }
            rvv_set_elem(tmp, i, sew, res);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, wnregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vrgatherei16.vv (OPIVV, funct6=0x0E) */
    if (funct3 == 0u && funct6 == 0x0Eu) {
        uint32_t idx_emul_x8 = (16u * cfg.lmul_x8) / sew;
        if (idx_emul_x8 == 0u || idx_emul_x8 > 64u) { take_trap(cpu, 2u, insn); return; }
        uint32_t idx_nregs = rvv_nregs(idx_emul_x8);
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, idx_nregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint32_t idx = (uint32_t)rvv_get_elem(cpu->v, rs1, i, 16u);
            uint64_t val = (idx < cfg.vlmax) ? rvv_get_elem(cpu->v, vs2, idx, sew) : 0u;
            rvv_set_elem(tmp, i, sew, val);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vslideup (0x0E, vx/vi) & vslidedown (0x0F, vx/vi) */
    if ((funct6 == 0x0Eu || funct6 == 0x0Fu) && (funct3 == 3u || funct3 == 4u)) {
        stall_vreg(cpu, vs2, nregs);
        if (funct3 == 4u) stall_gpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint64_t off = (funct3 == 4u) ? cpu->x[rs1] : (uint64_t)rs1;
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            if (funct6 == 0x0Eu) {
                if ((uint64_t)i >= off) {
                    uint32_t src_i = (uint32_t)((uint64_t)i - off);
                    rvv_set_elem(tmp, i, sew, rvv_get_elem(cpu->v, vs2, src_i, sew));
                }
            } else {
                uint64_t src_i = (uint64_t)i + off;
                uint64_t val = (src_i < (uint64_t)cfg.vlmax)
                             ? rvv_get_elem(cpu->v, vs2, (uint32_t)src_i, sew) : 0u;
                rvv_set_elem(tmp, i, sew, val);
            }
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vrgather (0x0C, vv/vx/vi) */
    if (funct6 == 0x0Cu) {
        stall_vreg(cpu, vs2, nregs);
        if (funct3 == 0u) stall_vreg(cpu, rs1, nregs);
        else if (funct3 == 4u) stall_gpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t idx = (funct3 == 0u) ? rvv_get_elem(cpu->v, rs1, i, sew)
                         : (funct3 == 4u) ? cpu->x[rs1] : (uint64_t)rs1;
            uint64_t val = (idx < (uint64_t)cfg.vlmax)
                         ? rvv_get_elem(cpu->v, vs2, (uint32_t)idx, sew) : 0u;
            rvv_set_elem(tmp, i, sew, val);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Mask-producing ops: vmadc(0x11), vmsbc(0x13), vmseq..vmsgt(0x18..0x1F) */
    bool is_mask_dst = (funct6 == 0x11u || funct6 == 0x13u || (funct6 >= 0x18u && funct6 <= 0x1Fu));
    if (is_mask_dst) {
        if ((funct6 == 0x13u || funct6 == 0x1Au || funct6 == 0x1Bu) && funct3 == 3u) {
            rvv_unimpl(cpu, insn); return;
        }
        if ((funct6 == 0x1Eu || funct6 == 0x1Fu) && funct3 == 0u) {
            rvv_unimpl(cpu, insn); return;
        }
        stall_vreg(cpu, vs2, nregs);
        if (funct3 == 0u) stall_vreg(cpu, rs1, nregs);
        else if (funct3 == 4u) stall_gpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);

        uint8_t mbuf[RVV_VLENB];
        memcpy(mbuf, cpu->v[vd], RVV_VLENB);
        uint64_t s_op2 = (funct3 == 4u) ? (cpu->x[rs1] & smask)
                                        : ((uint64_t)sext_bits(rs1, 5u) & smask);
        for (uint32_t i = i0; i < vl; ++i) {
            bool carry_op = (funct6 == 0x11u || funct6 == 0x13u);
            if (!carry_op && !rvv_active(cpu, vm, i)) continue;
            uint64_t a = rvv_get_elem(cpu->v, vs2, i, sew);
            uint64_t b = (funct3 == 0u) ? rvv_get_elem(cpu->v, rs1, i, sew) : s_op2;
            int64_t sa = rvv_sext(a, sew);
            int64_t sb = rvv_sext(b, sew);
            uint32_t res = 0u;
            switch (funct6) {
                case 0x11u: { /* vmadc */
                    uint64_t c = (vm == 0u) ? (uint64_t)rvv_get_mask(cpu->v, 0u, i) : 0u;
                    if (sew < 64u) {
                        res = ((a + b + c) > smask) ? 1u : 0u;
                    } else {
                        uint64_t s1 = a + b;
                        uint64_t s2 = s1 + c;
                        res = (s1 < a || s2 < s1) ? 1u : 0u;
                    }
                    break;
                }
                case 0x13u: { /* vmsbc */
                    uint64_t c = (vm == 0u) ? (uint64_t)rvv_get_mask(cpu->v, 0u, i) : 0u;
                    res = (a < b || (c != 0u && a == b)) ? 1u : 0u;
                    break;
                }
                case 0x18u: res = (a == b) ? 1u : 0u; break;
                case 0x19u: res = (a != b) ? 1u : 0u; break;
                case 0x1Au: res = (a < b) ? 1u : 0u; break;
                case 0x1Bu: res = (sa < sb) ? 1u : 0u; break;
                case 0x1Cu: res = (a <= b) ? 1u : 0u; break;
                case 0x1Du: res = (sa <= sb) ? 1u : 0u; break;
                case 0x1Eu: res = (a > b) ? 1u : 0u; break;
                case 0x1Fu: res = (sa > sb) ? 1u : 0u; break;
                default: break;
            }
            rvv_set_mask_buf(mbuf, i, res);
        }
        memcpy(cpu->v[vd], mbuf, RVV_VLENB);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Element-wise OPIVV / OPIVX / OPIVI */
    bool is_mv = (funct6 == 0x17u && vm == 1u);
    if (!is_mv) stall_vreg(cpu, vs2, nregs);
    if (funct3 == 0u) stall_vreg(cpu, rs1, nregs);
    else if (funct3 == 4u) stall_gpr(cpu, rs1);
    if (vm == 0u) stall_vreg(cpu, 0u, 1u);

    uint8_t tmp[8][RVV_VLENB];
    rvv_load_dst_buf(tmp, cpu, vd, nregs);
    uint64_t s_simm = (uint64_t)sext_bits(rs1, 5u) & smask;
    uint64_t s_xreg = (funct3 == 4u) ? (cpu->x[rs1] & smask) : 0u;
    uint64_t lat = (funct6 == 0x27u) ? 4u : 2u;

    for (uint32_t i = i0; i < vl; ++i) {
        bool unmasked_special = (funct6 == 0x10u || funct6 == 0x12u || funct6 == 0x17u);
        if (!unmasked_special && !rvv_active(cpu, vm, i)) continue;
        uint64_t a = is_mv ? 0u : rvv_get_elem(cpu->v, vs2, i, sew);
        uint64_t b = (funct3 == 0u) ? rvv_get_elem(cpu->v, rs1, i, sew)
                   : (funct3 == 4u) ? s_xreg : s_simm;
        uint64_t bu = (funct3 == 0u) ? rvv_get_elem(cpu->v, rs1, i, sew)
                    : (funct3 == 4u) ? cpu->x[rs1] : (uint64_t)rs1;
        int64_t sa = rvv_sext(a, sew);
        int64_t sb = rvv_sext(b, sew);
        uint64_t res = 0u;

        switch (funct6) {
            case 0x00u: res = a + b; break; /* vadd */
            case 0x02u: /* vsub */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = a - b; break;
            case 0x03u: /* vrsub */
                if (funct3 == 0u) { rvv_unimpl(cpu, insn); return; }
                res = b - a; break;
            case 0x04u: /* vminu */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = (a < b) ? a : b; break;
            case 0x05u: /* vmin */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = (sa < sb) ? a : b; break;
            case 0x06u: /* vmaxu */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = (a > b) ? a : b; break;
            case 0x07u: /* vmax */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = (sa > sb) ? a : b; break;
            case 0x09u: res = a & b; break; /* vand */
            case 0x0Au: res = a | b; break; /* vor */
            case 0x0Bu: res = a ^ b; break; /* vxor */
            case 0x10u: /* vadc */
                if (vm != 0u) { rvv_unimpl(cpu, insn); return; }
                res = a + b + (uint64_t)rvv_get_mask(cpu->v, 0u, i); break;
            case 0x12u: /* vsbc */
                if (vm != 0u || funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                res = a - b - (uint64_t)rvv_get_mask(cpu->v, 0u, i); break;
            case 0x17u: /* vmerge / vmv.v.* */
                res = (vm != 0u || rvv_get_mask(cpu->v, 0u, i) != 0u) ? b : a; break;
            case 0x20u: /* vsaddu */
                if (sew < 64u) {
                    res = rvv_sat_u(a + b, sew, &cpu->vxsat);
                } else {
                    res = a + b;
                    if (res < a) { res = UINT64_MAX; cpu->vxsat = 1u; }
                }
                break;
            case 0x21u: /* vsadd */
                if (sew < 64u) {
                    res = rvv_sat_s(sa + sb, sew, &cpu->vxsat);
                } else {
                    uint64_t sum = a + b;
                    bool ovf = (((~(a ^ b)) & (a ^ sum)) >> 63) != 0u;
                    if (ovf) {
                        cpu->vxsat = 1u;
                        res = (sa < 0) ? (UINT64_C(1) << 63) : (uint64_t)INT64_MAX;
                    } else {
                        res = sum;
                    }
                }
                break;
            case 0x22u: /* vssubu */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                if (a < b) { res = 0u; cpu->vxsat = 1u; }
                else { res = a - b; }
                break;
            case 0x23u: /* vssub */
                if (funct3 == 3u) { rvv_unimpl(cpu, insn); return; }
                if (sew < 64u) {
                    res = rvv_sat_s(sa - sb, sew, &cpu->vxsat);
                } else {
                    uint64_t diff = a - b;
                    bool ovf = (((a ^ b) & (a ^ diff)) >> 63) != 0u;
                    if (ovf) {
                        cpu->vxsat = 1u;
                        res = (sa < 0) ? (UINT64_C(1) << 63) : (uint64_t)INT64_MAX;
                    } else {
                        res = diff;
                    }
                }
                break;
            case 0x25u: res = a << (uint32_t)(bu & (sew - 1u)); break; /* vsll */
            case 0x27u: /* vsmul */
                res = rvv_vsmul(a, b, sew, cpu->vxrm, &cpu->vxsat); break;
            case 0x28u: res = a >> (uint32_t)(bu & (sew - 1u)); break; /* vsrl */
            case 0x29u: res = (uint64_t)(sa >> (uint32_t)(bu & (sew - 1u))); break; /* vsra */
            case 0x2Au: res = rvv_round_shr_u(a, (uint32_t)(bu & (sew - 1u)), cpu->vxrm); break;
            case 0x2Bu: res = (uint64_t)rvv_round_shr_s(sa, (uint32_t)(bu & (sew - 1u)), cpu->vxrm); break;
            default:
                rvv_unimpl(cpu, insn);
                return;
        }
        rvv_set_elem(tmp, i, sew, res & smask);
    }

    rvv_store_dst_buf(cpu, vd, tmp, nregs);
    rvv_charge_beats(cpu, nregs);
    set_vreg_ready(cpu, vd, nregs, lat);
    cpu->vstart = 0u;
    cpu->pc = next_pc;
}

static void rvv_exec_op_mv(rv_cpu_t *cpu, uint32_t insn, uint64_t next_pc) {
    uint32_t vd     = (insn >> 7) & 31u;
    uint32_t funct3 = (insn >> 12) & 7u; /* 2=OPMVV, 6=OPMVX */
    uint32_t rs1    = (insn >> 15) & 31u;
    uint32_t vs2    = (insn >> 20) & 31u;
    uint32_t vm     = (insn >> 25) & 1u;
    uint32_t funct6 = (insn >> 26) & 0x3Fu;

    rvv_cfg_t cfg = rvv_decode_vtype(cpu->vtype);
    if (cfg.vill) {
        take_trap(cpu, 2u, insn);
        return;
    }
    uint32_t sew = cfg.sew;
    uint32_t nregs = rvv_nregs(cfg.lmul_x8);
    uint32_t vl = (uint32_t)cpu->vl;
    uint32_t i0 = (uint32_t)cpu->vstart;
    uint64_t smask = rvv_sew_mask(sew);

    /* Single-width reductions: 0x00..0x07 (OPMVV) */
    if (funct3 == 2u && funct6 <= 0x07u) {
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, 1u);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        if (vl > 0u) {
            uint64_t acc = rvv_get_elem(cpu->v, rs1, 0u, sew);
            for (uint32_t i = 0u; i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                uint64_t e = rvv_get_elem(cpu->v, vs2, i, sew);
                switch (funct6) {
                    case 0x00u: acc = (acc + e) & smask; break;
                    case 0x01u: acc = (acc & e) & smask; break;
                    case 0x02u: acc = (acc | e) & smask; break;
                    case 0x03u: acc = (acc ^ e) & smask; break;
                    case 0x04u: acc = (e < acc) ? e : acc; break;
                    case 0x05u: acc = (rvv_sext(e, sew) < rvv_sext(acc, sew)) ? e : acc; break;
                    case 0x06u: acc = (e > acc) ? e : acc; break;
                    case 0x07u: acc = (rvv_sext(e, sew) > rvv_sext(acc, sew)) ? e : acc; break;
                    default: break;
                }
            }
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd, 1u);
            rvv_set_elem(tmp, 0u, sew, acc);
            rvv_store_dst_buf(cpu, vd, tmp, 1u);
        }
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 4u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vslide1up.vx (0x0E) / vslide1down.vx (0x0F) (OPMVX) */
    if (funct3 == 6u && (funct6 == 0x0Eu || funct6 == 0x0Fu)) {
        stall_vreg(cpu, vs2, nregs);
        stall_gpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint64_t sx = cpu->x[rs1] & smask;
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t val;
            if (funct6 == 0x0Eu) {
                val = (i == 0u) ? sx : rvv_get_elem(cpu->v, vs2, i - 1u, sew);
            } else {
                val = (i + 1u == vl) ? sx : rvv_get_elem(cpu->v, vs2, i + 1u, sew);
            }
            rvv_set_elem(tmp, i, sew, val);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* VWXUNARY0 (0x10 OPMVV): vmv.x.s, vcpop.m, vfirst.m; VRXUNARY0 (0x10 OPMVX): vmv.s.x */
    if (funct6 == 0x10u) {
        if (funct3 == 2u) {
            if (rs1 == 0x00u && vm == 1u) {
                /* vmv.x.s */
                stall_vreg(cpu, vs2, 1u);
                uint64_t val = (uint64_t)rvv_sext(rvv_get_elem(cpu->v, vs2, 0u, sew), sew);
                write_gpr(cpu, vd, val);
                set_gpr_ready(cpu, vd, 2u);
            } else if (rs1 == 0x10u) {
                /* vcpop.m */
                stall_vreg(cpu, vs2, 1u);
                if (vm == 0u) stall_vreg(cpu, 0u, 1u);
                uint64_t cnt = 0u;
                for (uint32_t i = 0u; i < vl; ++i) {
                    if (rvv_active(cpu, vm, i) && rvv_get_mask(cpu->v, vs2, i) != 0u) {
                        cnt++;
                    }
                }
                write_gpr(cpu, vd, cnt);
                set_gpr_ready(cpu, vd, 2u);
            } else if (rs1 == 0x11u) {
                /* vfirst.m */
                stall_vreg(cpu, vs2, 1u);
                if (vm == 0u) stall_vreg(cpu, 0u, 1u);
                uint64_t found = ~UINT64_C(0);
                for (uint32_t i = 0u; i < vl; ++i) {
                    if (rvv_active(cpu, vm, i) && rvv_get_mask(cpu->v, vs2, i) != 0u) {
                        found = (uint64_t)i;
                        break;
                    }
                }
                write_gpr(cpu, vd, found);
                set_gpr_ready(cpu, vd, 2u);
            } else {
                rvv_unimpl(cpu, insn);
                return;
            }
        } else {
            /* vmv.s.x */
            if (vs2 != 0u || vm != 1u) { rvv_unimpl(cpu, insn); return; }
            stall_gpr(cpu, rs1);
            if (vl > 0u) {
                uint8_t tmp[8][RVV_VLENB];
                rvv_load_dst_buf(tmp, cpu, vd, 1u);
                rvv_set_elem(tmp, 0u, sew, cpu->x[rs1] & smask);
                rvv_store_dst_buf(cpu, vd, tmp, 1u);
            }
            set_vreg_ready(cpu, vd, 1u, 2u);
        }
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* VXUNARY0 (0x12 OPMVV): vzext.vf{2,4,8} / vsext.vf{2,4,8} */
    if (funct3 == 2u && funct6 == 0x12u) {
        uint32_t factor = 0u;
        bool is_sext = false;
        switch (rs1) {
            case 0x02u: factor = 8u; is_sext = false; break;
            case 0x03u: factor = 8u; is_sext = true;  break;
            case 0x04u: factor = 4u; is_sext = false; break;
            case 0x05u: factor = 4u; is_sext = true;  break;
            case 0x06u: factor = 2u; is_sext = false; break;
            case 0x07u: factor = 2u; is_sext = true;  break;
            default: rvv_unimpl(cpu, insn); return;
        }
        if (sew < 8u * factor) { take_trap(cpu, 2u, insn); return; }
        uint32_t src_eew = sew / factor;
        uint32_t src_nregs = rvv_nregs((cfg.lmul_x8 + factor - 1u) / factor);
        stall_vreg(cpu, vs2, src_nregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t e = rvv_get_elem(cpu->v, vs2, i, src_eew);
            uint64_t res = is_sext ? ((uint64_t)rvv_sext(e, src_eew) & smask) : e;
            rvv_set_elem(tmp, i, sew, res);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* VMUNARY0 (0x14 OPMVV): vmsbf.m, vmsof.m, vmsif.m, viota.m, vid.v */
    if (funct3 == 2u && funct6 == 0x14u) {
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        if (rs1 == 0x01u || rs1 == 0x02u || rs1 == 0x03u) {
            stall_vreg(cpu, vs2, 1u);
            uint8_t mbuf[RVV_VLENB];
            memcpy(mbuf, cpu->v[vd], RVV_VLENB);
            bool seen = false;
            for (uint32_t i = 0u; i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                uint32_t bit = rvv_get_mask(cpu->v, vs2, i);
                uint32_t out = 0u;
                if (rs1 == 0x01u) out = (!seen && bit == 0u) ? 1u : 0u;      /* vmsbf */
                else if (rs1 == 0x02u) out = (!seen && bit != 0u) ? 1u : 0u; /* vmsof */
                else out = (!seen) ? 1u : 0u;                                /* vmsif */
                if (bit != 0u) seen = true;
                rvv_set_mask_buf(mbuf, i, out);
            }
            memcpy(cpu->v[vd], mbuf, RVV_VLENB);
            set_vreg_ready(cpu, vd, 1u, 2u);
        } else if (rs1 == 0x10u || (rs1 == 0x11u && vs2 == 0u)) {
            if (rs1 == 0x10u) stall_vreg(cpu, vs2, 1u);
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd, nregs);
            uint64_t sum = 0u;
            for (uint32_t i = (rs1 == 0x10u ? 0u : i0); i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                if (rs1 == 0x10u) {
                    rvv_set_elem(tmp, i, sew, sum & smask);
                    if (rvv_get_mask(cpu->v, vs2, i) != 0u) sum++;
                } else {
                    rvv_set_elem(tmp, i, sew, (uint64_t)i & smask);
                }
            }
            rvv_store_dst_buf(cpu, vd, tmp, nregs);
            rvv_charge_beats(cpu, nregs);
            set_vreg_ready(cpu, vd, nregs, 2u);
        } else {
            rvv_unimpl(cpu, insn);
            return;
        }
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vcompress.vm (0x17 OPMVV, vm=1) */
    if (funct3 == 2u && funct6 == 0x17u && vm == 1u) {
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        uint32_t dst_i = 0u;
        for (uint32_t i = 0u; i < vl; ++i) {
            if (rvv_get_mask(cpu->v, rs1, i) != 0u) {
                rvv_set_elem(tmp, dst_i++, sew, rvv_get_elem(cpu->v, vs2, i, sew));
            }
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 3u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Mask-register logical ops: 0x18..0x1F (OPMVV, vm=1) */
    if (funct3 == 2u && funct6 >= 0x18u && funct6 <= 0x1Fu && vm == 1u) {
        stall_vreg(cpu, vs2, 1u);
        stall_vreg(cpu, rs1, 1u);
        uint8_t mbuf[RVV_VLENB];
        memcpy(mbuf, cpu->v[vd], RVV_VLENB);
        for (uint32_t i = i0; i < vl; ++i) {
            uint32_t a = rvv_get_mask(cpu->v, vs2, i);
            uint32_t b = rvv_get_mask(cpu->v, rs1, i);
            uint32_t r = 0u;
            switch (funct6) {
                case 0x18u: r = a & (b ^ 1u); break;        /* vmandn */
                case 0x19u: r = a & b; break;               /* vmand  */
                case 0x1Au: r = a | b; break;               /* vmor   */
                case 0x1Bu: r = a ^ b; break;               /* vmxor  */
                case 0x1Cu: r = a | (b ^ 1u); break;        /* vmorn  */
                case 0x1Du: r = (a & b) ^ 1u; break;        /* vmnand */
                case 0x1Eu: r = (a | b) ^ 1u; break;        /* vmnor  */
                case 0x1Fu: r = (a ^ b) ^ 1u; break;        /* vmxnor */
                default: break;
            }
            rvv_set_mask_buf(mbuf, i, r);
        }
        memcpy(cpu->v[vd], mbuf, RVV_VLENB);
        set_vreg_ready(cpu, vd, 1u, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Widening integer arithmetic & multiply-accumulate: 0x30..0x3F */
    if (funct6 >= 0x30u && funct6 <= 0x3Fu) {
        if (funct6 == 0x39u || (funct6 == 0x3Eu && funct3 != 6u)) {
            rvv_unimpl(cpu, insn);
            return;
        }
        if (sew >= 64u || cfg.lmul_x8 * 2u > 64u) { take_trap(cpu, 2u, insn); return; }
        uint32_t wsew = sew * 2u;
        uint64_t wmask = rvv_sew_mask(wsew);
        uint32_t wnregs = rvv_nregs(cfg.lmul_x8 * 2u);
        bool vs2_wide = (funct6 >= 0x34u && funct6 <= 0x37u);
        bool is_macc  = (funct6 >= 0x3Cu);
        stall_vreg(cpu, vs2, vs2_wide ? wnregs : nregs);
        if (funct3 == 2u) stall_vreg(cpu, rs1, nregs);
        else stall_gpr(cpu, rs1);
        if (is_macc) stall_vreg(cpu, vd, wnregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);

        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, wnregs);
        uint64_t sx = (funct3 == 6u) ? (cpu->x[rs1] & smask) : 0u;
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t a = rvv_get_elem(cpu->v, vs2, i, vs2_wide ? wsew : sew);
            uint64_t b = (funct3 == 2u) ? rvv_get_elem(cpu->v, rs1, i, sew) : sx;
            int64_t sa = rvv_sext(a, vs2_wide ? wsew : sew);
            int64_t sb = rvv_sext(b, sew);
            uint64_t res = 0u;
            switch (funct6) {
                case 0x30u: res = a + b; break;                                   /* vwaddu.vv/vx */
                case 0x31u: res = (uint64_t)(sa + sb); break;                     /* vwadd.vv/vx  */
                case 0x32u: res = a - b; break;                                   /* vwsubu.vv/vx */
                case 0x33u: res = (uint64_t)(sa - sb); break;                     /* vwsub.vv/vx  */
                case 0x34u: res = a + b; break;                                   /* vwaddu.wv/wx */
                case 0x35u: res = (uint64_t)(sa + sb); break;                     /* vwadd.wv/wx  */
                case 0x36u: res = a - b; break;                                   /* vwsubu.wv/wx */
                case 0x37u: res = (uint64_t)(sa - sb); break;                     /* vwsub.wv/wx  */
                case 0x38u: res = a * b; break;                                   /* vwmulu       */
                case 0x3Au: res = (uint64_t)(sa * (int64_t)b); break;             /* vwmulsu      */
                case 0x3Bu: res = (uint64_t)(sa * sb); break;                     /* vwmul        */
                case 0x3Cu: res = rvv_get_elem(cpu->v, vd, i, wsew) + b * a; break; /* vwmaccu */
                case 0x3Du: res = rvv_get_elem(cpu->v, vd, i, wsew) + (uint64_t)(sb * sa); break; /* vwmacc */
                case 0x3Eu: res = rvv_get_elem(cpu->v, vd, i, wsew) + (uint64_t)((int64_t)b * sa); break; /* vwmaccus */
                case 0x3Fu: res = rvv_get_elem(cpu->v, vd, i, wsew) + (uint64_t)(sb * (int64_t)a); break; /* vwmaccsu */
                default: break;
            }
            rvv_set_elem(tmp, i, wsew, res & wmask);
        }
        rvv_store_dst_buf(cpu, vd, tmp, wnregs);
        rvv_charge_beats(cpu, wnregs);
        set_vreg_ready(cpu, vd, wnregs, (funct6 >= 0x38u) ? 4u : 3u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Single-width OPMVV/OPMVX: vaadd/vasub, vdiv/vrem, vmul*, vmadd/vmacc */
    bool is_div = (funct6 >= 0x20u && funct6 <= 0x23u);
    bool is_mul = (funct6 >= 0x24u && funct6 <= 0x27u);
    bool is_mac = (funct6 == 0x29u || funct6 == 0x2Bu || funct6 == 0x2Du || funct6 == 0x2Fu);
    bool is_avg = (funct6 >= 0x08u && funct6 <= 0x0Bu);
    if (!is_div && !is_mul && !is_mac && !is_avg) {
        rvv_unimpl(cpu, insn);
        return;
    }

    stall_vreg(cpu, vs2, nregs);
    if (funct3 == 2u) stall_vreg(cpu, rs1, nregs);
    else stall_gpr(cpu, rs1);
    if (is_mac) stall_vreg(cpu, vd, nregs);
    if (vm == 0u) stall_vreg(cpu, 0u, 1u);

    uint64_t lat = is_avg ? 2u : 4u;
    if (is_div) {
        stall_until(cpu, cpu->vdiv_ready);
        lat = ((sew == 64u) ? 32u : 16u) * (uint64_t)nregs;
        cpu->vdiv_ready = cpu->cycle + lat;
    }

    uint8_t tmp[8][RVV_VLENB];
    rvv_load_dst_buf(tmp, cpu, vd, nregs);
    uint64_t sx = (funct3 == 6u) ? (cpu->x[rs1] & smask) : 0u;
    int64_t min_s = -(int64_t)((UINT64_C(1) << (sew - 1u)) - 1u) - 1;

    for (uint32_t i = i0; i < vl; ++i) {
        if (!rvv_active(cpu, vm, i)) continue;
        uint64_t a = rvv_get_elem(cpu->v, vs2, i, sew);
        uint64_t b = (funct3 == 2u) ? rvv_get_elem(cpu->v, rs1, i, sew) : sx;
        int64_t sa = rvv_sext(a, sew);
        int64_t sb = rvv_sext(b, sew);
        uint64_t res = 0u;
        switch (funct6) {
            case 0x08u: /* vaaddu */
                if (sew < 64u) {
                    res = rvv_round_shr_u(a + b, 1u, cpu->vxrm);
                } else {
                    uint64_t s = a + b;
                    uint64_t c = (s < a) ? 1u : 0u;
                    uint64_t q = (s >> 1) | (c << 63);
                    res = q + rvv_vxrm_inc(cpu->vxrm, s & 1u, false, q & 1u);
                }
                break;
            case 0x09u: /* vaadd */
                if (sew < 64u) {
                    res = (uint64_t)rvv_round_shr_s(sa + sb, 1u, cpu->vxrm);
                } else {
                    uint64_t s = a + b;
                    uint64_t c = (s < a) ? 1u : 0u;
                    uint64_t b64 = (a >> 63) ^ (b >> 63) ^ c;
                    uint64_t q = (s >> 1) | (b64 << 63);
                    res = q + rvv_vxrm_inc(cpu->vxrm, s & 1u, false, q & 1u);
                }
                break;
            case 0x0Au: /* vasubu */
                if (sew < 64u) {
                    res = (uint64_t)rvv_round_shr_s((int64_t)a - (int64_t)b, 1u, cpu->vxrm);
                } else {
                    uint64_t d = a - b;
                    uint64_t brw = (a < b) ? 1u : 0u;
                    uint64_t q = (d >> 1) | (brw << 63);
                    res = q + rvv_vxrm_inc(cpu->vxrm, d & 1u, false, q & 1u);
                }
                break;
            case 0x0Bu: /* vasub */
                if (sew < 64u) {
                    res = (uint64_t)rvv_round_shr_s(sa - sb, 1u, cpu->vxrm);
                } else {
                    uint64_t d = a - b;
                    uint64_t brw = (a < b) ? 1u : 0u;
                    uint64_t b64 = (a >> 63) ^ (b >> 63) ^ brw;
                    uint64_t q = (d >> 1) | (b64 << 63);
                    res = q + rvv_vxrm_inc(cpu->vxrm, d & 1u, false, q & 1u);
                }
                break;
            case 0x20u: res = (b == 0u) ? smask : (a / b); break; /* vdivu */
            case 0x21u: /* vdiv */
                if (sb == 0) res = smask;
                else if (sa == min_s && sb == -1) res = (uint64_t)min_s;
                else res = (uint64_t)(sa / sb);
                break;
            case 0x22u: res = (b == 0u) ? a : (a % b); break; /* vremu */
            case 0x23u: /* vrem */
                if (sb == 0) res = a;
                else if (sa == min_s && sb == -1) res = 0u;
                else res = (uint64_t)(sa % sb);
                break;
            case 0x24u: /* vmulhu */
                res = (sew == 64u) ? mulhu64(a, b) : ((a * b) >> sew); break;
            case 0x25u: /* vmul */
                res = a * b; break;
            case 0x26u: /* vmulhsu */
                res = (sew == 64u) ? mulhsu64(a, b) : ((uint64_t)(sa * (int64_t)b) >> sew); break;
            case 0x27u: /* vmulh */
                res = (sew == 64u) ? mulh64(a, b) : ((uint64_t)(sa * sb) >> sew); break;
            case 0x29u: res = b * rvv_get_elem(cpu->v, vd, i, sew) + a; break; /* vmadd  */
            case 0x2Bu: res = a - b * rvv_get_elem(cpu->v, vd, i, sew); break; /* vnmsub */
            case 0x2Du: res = rvv_get_elem(cpu->v, vd, i, sew) + b * a; break; /* vmacc  */
            case 0x2Fu: res = rvv_get_elem(cpu->v, vd, i, sew) - b * a; break; /* vnmsac */
            default: break;
        }
        rvv_set_elem(tmp, i, sew, res & smask);
    }

    rvv_store_dst_buf(cpu, vd, tmp, nregs);
    rvv_charge_beats(cpu, nregs);
    set_vreg_ready(cpu, vd, nregs, lat);
    cpu->vstart = 0u;
    cpu->pc = next_pc;
}

static void rvv_exec_op_fv(rv_cpu_t *cpu, uint32_t insn, uint64_t next_pc) {
    uint32_t vd     = (insn >> 7) & 31u;
    uint32_t funct3 = (insn >> 12) & 7u; /* 1=OPFVV, 5=OPFVF */
    uint32_t rs1    = (insn >> 15) & 31u;
    uint32_t vs2    = (insn >> 20) & 31u;
    uint32_t vm     = (insn >> 25) & 1u;
    uint32_t funct6 = (insn >> 26) & 0x3Fu;

    rvv_cfg_t cfg = rvv_decode_vtype(cpu->vtype);
    if (cfg.vill) {
        take_trap(cpu, 2u, insn);
        return;
    }
    uint32_t sew = cfg.sew;
    uint32_t nregs = rvv_nregs(cfg.lmul_x8);
    uint32_t vl = (uint32_t)cpu->vl;
    uint32_t i0 = (uint32_t)cpu->vstart;
    uint32_t frm = (cpu->fcsr >> 5) & 7u;

    /* VFUNARY0 (0x12 OPFVV): vfcvt / vfwcvt / vfncvt (note SEW=16 allowed for widening/narrowing!) */
    if (funct3 == 1u && funct6 == 0x12u) {
        bool is_wide   = (rs1 >= 0x08u && rs1 <= 0x0Fu);
        bool is_narrow = (rs1 >= 0x10u && rs1 <= 0x17u);
        uint32_t wsew = sew * 2u;
        uint32_t wnregs = (is_wide || is_narrow) ? rvv_nregs(cfg.lmul_x8 * 2u) : nregs;
        if ((is_wide || is_narrow) && (sew >= 64u || cfg.lmul_x8 * 2u > 64u)) {
            take_trap(cpu, 2u, insn);
            return;
        }
        uint32_t dst_eew = is_wide ? wsew : sew;
        uint32_t src_eew = is_narrow ? wsew : sew;
        uint32_t dst_nregs = is_wide ? wnregs : nregs;
        uint32_t src_nregs = is_narrow ? wnregs : nregs;
        stall_vreg(cpu, vs2, src_nregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);

        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, dst_nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t s = rvv_get_elem(cpu->v, vs2, i, src_eew);
            uint64_t d = 0u;
            switch (rs1) {
                case 0x00u: /* vfcvt.xu.f.v */
                case 0x01u: /* vfcvt.x.f.v  */
                case 0x06u: /* vfcvt.rtz.xu.f.v */
                case 0x07u: /* vfcvt.rtz.x.f.v  */ {
                    if (sew != 32u && sew != 64u) { rvv_unimpl(cpu, insn); return; }
                    uint64_t db = (sew == 32u) ? (f32_is_nan((uint32_t)s) ? F64_QNAN : f64_to_u64((double)u32_to_f32((uint32_t)s))) : s;
                    uint32_t rm = (rs1 >= 0x06u) ? 1u : frm;
                    d = rvv_fcvt_f64_to_int_w(db, (rs1 & 1u) != 0u, sew, rm);
                    break;
                }
                case 0x02u: /* vfcvt.f.xu.v */
                    if (sew == 32u) d = f32_to_u32((float)(uint32_t)s);
                    else if (sew == 64u) d = f64_to_u64((double)s);
                    else { rvv_unimpl(cpu, insn); return; }
                    break;
                case 0x03u: /* vfcvt.f.x.v */
                    if (sew == 32u) d = f32_to_u32((float)(int32_t)(uint32_t)s);
                    else if (sew == 64u) d = f64_to_u64((double)(int64_t)s);
                    else { rvv_unimpl(cpu, insn); return; }
                    break;
                case 0x08u: /* vfwcvt.xu.f.v */
                case 0x09u: /* vfwcvt.x.f.v  */
                case 0x0Eu: /* vfwcvt.rtz.xu.f.v */
                case 0x0Fu: /* vfwcvt.rtz.x.f.v  */ {
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    uint64_t db = f32_is_nan((uint32_t)s) ? F64_QNAN : f64_to_u64((double)u32_to_f32((uint32_t)s));
                    uint32_t rm = (rs1 >= 0x0Eu) ? 1u : frm;
                    d = rvv_fcvt_f64_to_int_w(db, (rs1 & 1u) != 0u, 64u, rm);
                    break;
                }
                case 0x0Au: /* vfwcvt.f.xu.v */
                    if (sew == 16u) d = f32_to_u32((float)(uint16_t)s);
                    else if (sew == 32u) d = f64_to_u64((double)(uint32_t)s);
                    else { rvv_unimpl(cpu, insn); return; }
                    break;
                case 0x0Bu: /* vfwcvt.f.x.v */
                    if (sew == 16u) d = f32_to_u32((float)(int16_t)(uint16_t)s);
                    else if (sew == 32u) d = f64_to_u64((double)(int32_t)(uint32_t)s);
                    else { rvv_unimpl(cpu, insn); return; }
                    break;
                case 0x0Cu: /* vfwcvt.f.f.v */
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    d = f32_is_nan((uint32_t)s) ? F64_QNAN : f64_canon(f64_to_u64((double)u32_to_f32((uint32_t)s)));
                    break;
                case 0x10u: /* vfncvt.xu.f.w */
                case 0x11u: /* vfncvt.x.f.w  */
                case 0x16u: /* vfncvt.rtz.xu.f.w */
                case 0x17u: /* vfncvt.rtz.x.f.w  */ {
                    uint64_t db;
                    if (wsew == 64u) db = s;
                    else if (wsew == 32u) db = f32_is_nan((uint32_t)s) ? F64_QNAN : f64_to_u64((double)u32_to_f32((uint32_t)s));
                    else { rvv_unimpl(cpu, insn); return; }
                    uint32_t rm = (rs1 >= 0x16u) ? 1u : frm;
                    d = rvv_fcvt_f64_to_int_w(db, (rs1 & 1u) != 0u, sew, rm);
                    break;
                }
                case 0x12u: /* vfncvt.f.xu.w */
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    d = f32_to_u32((float)s);
                    break;
                case 0x13u: /* vfncvt.f.x.w */
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    d = f32_to_u32((float)(int64_t)s);
                    break;
                case 0x14u: /* vfncvt.f.f.w */
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    d = f32_canon(f32_to_u32((float)u64_to_f64(s)));
                    break;
                case 0x15u: /* vfncvt.rod.f.f.w */
                    if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
                    d = rvv_f64_to_f32_rod(s);
                    break;
                default:
                    rvv_unimpl(cpu, insn);
                    return;
            }
            rvv_set_elem(tmp, i, dst_eew, d);
        }
        rvv_store_dst_buf(cpu, vd, tmp, dst_nregs);
        rvv_charge_beats(cpu, wnregs);
        set_vreg_ready(cpu, vd, dst_nregs, 4u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    if (sew != 32u && sew != 64u) {
        rvv_unimpl(cpu, insn);
        return;
    }

    uint64_t f_scalar = (funct3 == 5u) ? ((sew == 32u) ? (uint64_t)f32_unbox(cpu->f[rs1]) : cpu->f[rs1]) : 0u;

    /* FP reductions: vfredusum(0x01), vfredosum(0x03), vfredmin(0x05), vfredmax(0x07) */
    if (funct3 == 1u && (funct6 == 0x01u || funct6 == 0x03u || funct6 == 0x05u || funct6 == 0x07u)) {
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, 1u);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        if (vl > 0u) {
            uint64_t acc = rvv_get_elem(cpu->v, rs1, 0u, sew);
            for (uint32_t i = 0u; i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                uint64_t e = rvv_get_elem(cpu->v, vs2, i, sew);
                if (sew == 32u) {
                    if (funct6 == 0x01u || funct6 == 0x03u) {
                        acc = f32_canon(f32_to_u32(u32_to_f32((uint32_t)acc) + u32_to_f32((uint32_t)e)));
                    } else {
                        acc = f32_minmax((uint32_t)acc, (uint32_t)e, funct6 == 0x07u);
                    }
                } else {
                    if (funct6 == 0x01u || funct6 == 0x03u) {
                        acc = f64_canon(f64_to_u64(u64_to_f64(acc) + u64_to_f64(e)));
                    } else {
                        acc = f64_minmax(acc, e, funct6 == 0x07u);
                    }
                }
            }
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd, 1u);
            rvv_set_elem(tmp, 0u, sew, acc);
            rvv_store_dst_buf(cpu, vd, tmp, 1u);
        }
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 5u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Widening FP reductions: vfwredusum(0x31), vfwredosum(0x33) */
    if (funct3 == 1u && (funct6 == 0x31u || funct6 == 0x33u)) {
        if (sew != 32u) { rvv_unimpl(cpu, insn); return; }
        stall_vreg(cpu, vs2, nregs);
        stall_vreg(cpu, rs1, 1u);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        if (vl > 0u) {
            uint64_t acc = rvv_get_elem(cpu->v, rs1, 0u, 64u);
            for (uint32_t i = 0u; i < vl; ++i) {
                if (!rvv_active(cpu, vm, i)) continue;
                uint32_t e32 = (uint32_t)rvv_get_elem(cpu->v, vs2, i, 32u);
                double ed = f32_is_nan(e32) ? u64_to_f64(F64_QNAN) : (double)u32_to_f32(e32);
                acc = f64_canon(f64_to_u64(u64_to_f64(acc) + ed));
            }
            uint8_t tmp[8][RVV_VLENB];
            rvv_load_dst_buf(tmp, cpu, vd, 1u);
            rvv_set_elem(tmp, 0u, 64u, acc);
            rvv_store_dst_buf(cpu, vd, tmp, 1u);
        }
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 5u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vfslide1up.vf (0x0E) / vfslide1down.vf (0x0F) (OPFVF) */
    if (funct3 == 5u && (funct6 == 0x0Eu || funct6 == 0x0Fu)) {
        stall_vreg(cpu, vs2, nregs);
        stall_fpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t val = (funct6 == 0x0Eu)
                ? ((i == 0u) ? f_scalar : rvv_get_elem(cpu->v, vs2, i - 1u, sew))
                : ((i + 1u == vl) ? f_scalar : rvv_get_elem(cpu->v, vs2, i + 1u, sew));
            rvv_set_elem(tmp, i, sew, val);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vfmv.f.s (0x10 OPFVV) / vfmv.s.f (0x10 OPFVF) */
    if (funct6 == 0x10u) {
        if (funct3 == 1u) {
            if (rs1 != 0u || vm != 1u) { rvv_unimpl(cpu, insn); return; }
            stall_vreg(cpu, vs2, 1u);
            uint64_t val = rvv_get_elem(cpu->v, vs2, 0u, sew);
            cpu->f[vd] = (sew == 32u) ? f32_box((uint32_t)val) : val;
            set_fpr_ready(cpu, vd, 2u);
        } else {
            if (vs2 != 0u || vm != 1u) { rvv_unimpl(cpu, insn); return; }
            stall_fpr(cpu, rs1);
            if (vl > 0u) {
                uint8_t tmp[8][RVV_VLENB];
                rvv_load_dst_buf(tmp, cpu, vd, 1u);
                rvv_set_elem(tmp, 0u, sew, f_scalar);
                rvv_store_dst_buf(cpu, vd, tmp, 1u);
            }
            set_vreg_ready(cpu, vd, 1u, 2u);
        }
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* VFUNARY1 (0x13 OPFVV): vfsqrt(0x00), vfrsqrt7(0x04), vfrec7(0x05), vfclass(0x10) */
    if (funct3 == 1u && funct6 == 0x13u) {
        stall_vreg(cpu, vs2, nregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint64_t lat = 2u;
        if (rs1 == 0x00u) {
            stall_until(cpu, cpu->vdiv_ready);
            lat = ((sew == 64u) ? 20u : 12u) * (uint64_t)nregs;
            cpu->vdiv_ready = cpu->cycle + lat;
        } else if (rs1 == 0x04u || rs1 == 0x05u) {
            lat = 4u;
        } else if (rs1 != 0x10u) {
            rvv_unimpl(cpu, insn);
            return;
        }
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t a = rvv_get_elem(cpu->v, vs2, i, sew);
            uint64_t r = 0u;
            if (sew == 32u) {
                uint32_t u = (uint32_t)a;
                if (rs1 == 0x00u) r = f32_sqrt_u32(u);
                else if (rs1 == 0x04u) r = rvv_f32_rsqrt7(u);
                else if (rs1 == 0x05u) r = rvv_f32_rec7(u, frm);
                else r = f32_classify(u);
            } else {
                if (rs1 == 0x00u) r = f64_sqrt_u64(a);
                else if (rs1 == 0x04u) r = rvv_f64_rsqrt7(a);
                else if (rs1 == 0x05u) r = rvv_f64_rec7(a, frm);
                else r = f64_classify(a);
            }
            rvv_set_elem(tmp, i, sew, r);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, lat);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* vfmerge.vfm (0x17 OPFVF vm=0) / vfmv.v.f (0x17 OPFVF vm=1) */
    if (funct3 == 5u && funct6 == 0x17u) {
        if (vm == 0u) { stall_vreg(cpu, vs2, nregs); stall_vreg(cpu, 0u, 1u); }
        stall_fpr(cpu, rs1);
        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, nregs);
        for (uint32_t i = i0; i < vl; ++i) {
            uint64_t val = (vm != 0u || rvv_get_mask(cpu->v, 0u, i) != 0u)
                         ? f_scalar : rvv_get_elem(cpu->v, vs2, i, sew);
            rvv_set_elem(tmp, i, sew, val);
        }
        rvv_store_dst_buf(cpu, vd, tmp, nregs);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, nregs, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* FP compares: vmfeq(0x18), vmfle(0x19), vmflt(0x1B), vmfne(0x1C), vmfgt(0x1D), vmfge(0x1F) */
    if (funct6 == 0x18u || funct6 == 0x19u || funct6 == 0x1Bu ||
        funct6 == 0x1Cu || funct6 == 0x1Du || funct6 == 0x1Fu) {
        if ((funct6 == 0x1Du || funct6 == 0x1Fu) && funct3 != 5u) {
            rvv_unimpl(cpu, insn); return;
        }
        stall_vreg(cpu, vs2, nregs);
        if (funct3 == 1u) stall_vreg(cpu, rs1, nregs);
        else stall_fpr(cpu, rs1);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);
        uint8_t mbuf[RVV_VLENB];
        memcpy(mbuf, cpu->v[vd], RVV_VLENB);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t a = rvv_get_elem(cpu->v, vs2, i, sew);
            uint64_t b = (funct3 == 1u) ? rvv_get_elem(cpu->v, rs1, i, sew) : f_scalar;
            bool nan = (sew == 32u) ? (f32_is_nan((uint32_t)a) || f32_is_nan((uint32_t)b))
                                    : (f64_is_nan(a) || f64_is_nan(b));
            uint32_t bit = 0u;
            if (nan) {
                bit = (funct6 == 0x1Cu) ? 1u : 0u;
            } else if (sew == 32u) {
                float fa = u32_to_f32((uint32_t)a), fb = u32_to_f32((uint32_t)b);
                switch (funct6) {
                    case 0x18u: bit = (fa == fb) ? 1u : 0u; break;
                    case 0x19u: bit = (fa <= fb) ? 1u : 0u; break;
                    case 0x1Bu: bit = (fa <  fb) ? 1u : 0u; break;
                    case 0x1Cu: bit = (fa != fb) ? 1u : 0u; break;
                    case 0x1Du: bit = (fa >  fb) ? 1u : 0u; break;
                    case 0x1Fu: bit = (fa >= fb) ? 1u : 0u; break;
                    default: break;
                }
            } else {
                double da = u64_to_f64(a), db = u64_to_f64(b);
                switch (funct6) {
                    case 0x18u: bit = (da == db) ? 1u : 0u; break;
                    case 0x19u: bit = (da <= db) ? 1u : 0u; break;
                    case 0x1Bu: bit = (da <  db) ? 1u : 0u; break;
                    case 0x1Cu: bit = (da != db) ? 1u : 0u; break;
                    case 0x1Du: bit = (da >  db) ? 1u : 0u; break;
                    case 0x1Fu: bit = (da >= db) ? 1u : 0u; break;
                    default: break;
                }
            }
            rvv_set_mask_buf(mbuf, i, bit);
        }
        memcpy(cpu->v[vd], mbuf, RVV_VLENB);
        rvv_charge_beats(cpu, nregs);
        set_vreg_ready(cpu, vd, 1u, 2u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Widening FP arithmetic & FMA: 0x30, 0x32, 0x34, 0x36, 0x38, 0x3C..0x3F (SEW=32 -> 64) */
    if (funct6 >= 0x30u) {
        if (sew != 32u || cfg.lmul_x8 * 2u > 64u) { rvv_unimpl(cpu, insn); return; }
        bool vs2_wide = (funct6 == 0x34u || funct6 == 0x36u);
        bool is_fma = (funct6 >= 0x3Cu && funct6 <= 0x3Fu);
        if (!vs2_wide && !is_fma && funct6 != 0x30u && funct6 != 0x32u && funct6 != 0x38u) {
            rvv_unimpl(cpu, insn);
            return;
        }
        uint32_t wnregs = rvv_nregs(cfg.lmul_x8 * 2u);
        stall_vreg(cpu, vs2, vs2_wide ? wnregs : nregs);
        if (funct3 == 1u) stall_vreg(cpu, rs1, nregs);
        else stall_fpr(cpu, rs1);
        if (is_fma) stall_vreg(cpu, vd, wnregs);
        if (vm == 0u) stall_vreg(cpu, 0u, 1u);

        uint8_t tmp[8][RVV_VLENB];
        rvv_load_dst_buf(tmp, cpu, vd, wnregs);
        for (uint32_t i = i0; i < vl; ++i) {
            if (!rvv_active(cpu, vm, i)) continue;
            uint64_t a64;
            if (vs2_wide) {
                a64 = rvv_get_elem(cpu->v, vs2, i, 64u);
            } else {
                uint32_t a32 = (uint32_t)rvv_get_elem(cpu->v, vs2, i, 32u);
                a64 = f32_is_nan(a32) ? F64_QNAN : f64_to_u64((double)u32_to_f32(a32));
            }
            uint32_t b32 = (funct3 == 1u) ? (uint32_t)rvv_get_elem(cpu->v, rs1, i, 32u) : (uint32_t)f_scalar;
            uint64_t b64 = f32_is_nan(b32) ? F64_QNAN : f64_to_u64((double)u32_to_f32(b32));
            uint64_t res = 0u;
            switch (funct6) {
                case 0x30u:
                case 0x34u: res = f64_canon(f64_to_u64(u64_to_f64(a64) + u64_to_f64(b64))); break;
                case 0x32u:
                case 0x36u: res = f64_canon(f64_to_u64(u64_to_f64(a64) - u64_to_f64(b64))); break;
                case 0x38u: res = f64_canon(f64_to_u64(u64_to_f64(a64) * u64_to_f64(b64))); break;
                case 0x3Cu: res = f64_fma_u64(b64, a64, rvv_get_elem(cpu->v, vd, i, 64u)); break;
                case 0x3Du: res = f64_fma_u64(b64 ^ UINT64_C(0x8000000000000000), a64,
                                              rvv_get_elem(cpu->v, vd, i, 64u) ^ UINT64_C(0x8000000000000000)); break;
                case 0x3Eu: res = f64_fma_u64(b64, a64,
                                              rvv_get_elem(cpu->v, vd, i, 64u) ^ UINT64_C(0x8000000000000000)); break;
                case 0x3Fu: res = f64_fma_u64(b64 ^ UINT64_C(0x8000000000000000), a64,
                                              rvv_get_elem(cpu->v, vd, i, 64u)); break;
                default: break;
            }
            rvv_set_elem(tmp, i, 64u, res);
        }
        rvv_store_dst_buf(cpu, vd, tmp, wnregs);
        rvv_charge_beats(cpu, wnregs);
        set_vreg_ready(cpu, vd, wnregs, is_fma ? 5u : 4u);
        cpu->vstart = 0u;
        cpu->pc = next_pc;
        return;
    }

    /* Single-width FP ALU, sign-inject, div, mul, FMA */
    bool is_div = (funct6 == 0x20u || funct6 == 0x21u);
    bool is_fma = (funct6 >= 0x28u && funct6 <= 0x2Fu);
    bool is_fast = (funct6 == 0x04u || funct6 == 0x06u || (funct6 >= 0x08u && funct6 <= 0x0Au));
    if ((funct6 == 0x21u || funct6 == 0x27u) && funct3 != 5u) {
        rvv_unimpl(cpu, insn);
        return;
    }
    if (!is_div && !is_fma && !is_fast && funct6 != 0x00u && funct6 != 0x02u &&
        funct6 != 0x24u && funct6 != 0x27u) {
        rvv_unimpl(cpu, insn);
        return;
    }

    stall_vreg(cpu, vs2, nregs);
    if (funct3 == 1u) stall_vreg(cpu, rs1, nregs);
    else stall_fpr(cpu, rs1);
    if (is_fma) stall_vreg(cpu, vd, nregs);
    if (vm == 0u) stall_vreg(cpu, 0u, 1u);

    uint64_t lat = is_fast ? 2u : (is_fma ? 5u : 4u);
    if (is_div) {
        stall_until(cpu, cpu->vdiv_ready);
        lat = ((sew == 64u) ? 20u : 12u) * (uint64_t)nregs;
        cpu->vdiv_ready = cpu->cycle + lat;
    }

    uint8_t tmp[8][RVV_VLENB];
    rvv_load_dst_buf(tmp, cpu, vd, nregs);
    for (uint32_t i = i0; i < vl; ++i) {
        if (!rvv_active(cpu, vm, i)) continue;
        uint64_t a = rvv_get_elem(cpu->v, vs2, i, sew);
        uint64_t b = (funct3 == 1u) ? rvv_get_elem(cpu->v, rs1, i, sew) : f_scalar;
        uint64_t res = 0u;
        if (sew == 32u) {
            uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
            uint32_t ud = is_fma ? (uint32_t)rvv_get_elem(cpu->v, vd, i, 32u) : 0u;
            switch (funct6) {
                case 0x00u: res = f32_canon(f32_to_u32(u32_to_f32(ua) + u32_to_f32(ub))); break;
                case 0x02u: res = f32_canon(f32_to_u32(u32_to_f32(ua) - u32_to_f32(ub))); break;
                case 0x04u: res = f32_minmax(ua, ub, false); break;
                case 0x06u: res = f32_minmax(ua, ub, true);  break;
                case 0x08u: res = (ua & UINT32_C(0x7FFFFFFF)) | (ub & UINT32_C(0x80000000)); break;
                case 0x09u: res = (ua & UINT32_C(0x7FFFFFFF)) | ((~ub) & UINT32_C(0x80000000)); break;
                case 0x0Au: res = ua ^ (ub & UINT32_C(0x80000000)); break;
                case 0x20u: res = f32_canon(f32_to_u32(u32_to_f32(ua) / u32_to_f32(ub))); break;
                case 0x21u: res = f32_canon(f32_to_u32(u32_to_f32(ub) / u32_to_f32(ua))); break;
                case 0x24u: res = f32_canon(f32_to_u32(u32_to_f32(ua) * u32_to_f32(ub))); break;
                case 0x27u: res = f32_canon(f32_to_u32(u32_to_f32(ub) - u32_to_f32(ua))); break;
                case 0x28u: res = f32_fma_u32(ub, ud, ua); break;
                case 0x29u: res = f32_fma_u32(ub ^ UINT32_C(0x80000000), ud, ua ^ UINT32_C(0x80000000)); break;
                case 0x2Au: res = f32_fma_u32(ub, ud, ua ^ UINT32_C(0x80000000)); break;
                case 0x2Bu: res = f32_fma_u32(ub ^ UINT32_C(0x80000000), ud, ua); break;
                case 0x2Cu: res = f32_fma_u32(ub, ua, ud); break;
                case 0x2Du: res = f32_fma_u32(ub ^ UINT32_C(0x80000000), ua, ud ^ UINT32_C(0x80000000)); break;
                case 0x2Eu: res = f32_fma_u32(ub, ua, ud ^ UINT32_C(0x80000000)); break;
                case 0x2Fu: res = f32_fma_u32(ub ^ UINT32_C(0x80000000), ua, ud); break;
                default: break;
            }
        } else {
            uint64_t ud = is_fma ? rvv_get_elem(cpu->v, vd, i, 64u) : 0u;
            switch (funct6) {
                case 0x00u: res = f64_canon(f64_to_u64(u64_to_f64(a) + u64_to_f64(b))); break;
                case 0x02u: res = f64_canon(f64_to_u64(u64_to_f64(a) - u64_to_f64(b))); break;
                case 0x04u: res = f64_minmax(a, b, false); break;
                case 0x06u: res = f64_minmax(a, b, true);  break;
                case 0x08u: res = (a & UINT64_C(0x7FFFFFFFFFFFFFFF)) | (b & UINT64_C(0x8000000000000000)); break;
                case 0x09u: res = (a & UINT64_C(0x7FFFFFFFFFFFFFFF)) | ((~b) & UINT64_C(0x8000000000000000)); break;
                case 0x0Au: res = a ^ (b & UINT64_C(0x8000000000000000)); break;
                case 0x20u: res = f64_canon(f64_to_u64(u64_to_f64(a) / u64_to_f64(b))); break;
                case 0x21u: res = f64_canon(f64_to_u64(u64_to_f64(b) / u64_to_f64(a))); break;
                case 0x24u: res = f64_canon(f64_to_u64(u64_to_f64(a) * u64_to_f64(b))); break;
                case 0x27u: res = f64_canon(f64_to_u64(u64_to_f64(b) - u64_to_f64(a))); break;
                case 0x28u: res = f64_fma_u64(b, ud, a); break;
                case 0x29u: res = f64_fma_u64(b ^ UINT64_C(0x8000000000000000), ud, a ^ UINT64_C(0x8000000000000000)); break;
                case 0x2Au: res = f64_fma_u64(b, ud, a ^ UINT64_C(0x8000000000000000)); break;
                case 0x2Bu: res = f64_fma_u64(b ^ UINT64_C(0x8000000000000000), ud, a); break;
                case 0x2Cu: res = f64_fma_u64(b, a, ud); break;
                case 0x2Du: res = f64_fma_u64(b ^ UINT64_C(0x8000000000000000), a, ud ^ UINT64_C(0x8000000000000000)); break;
                case 0x2Eu: res = f64_fma_u64(b, a, ud ^ UINT64_C(0x8000000000000000)); break;
                case 0x2Fu: res = f64_fma_u64(b ^ UINT64_C(0x8000000000000000), a, ud); break;
                default: break;
            }
        }
        rvv_set_elem(tmp, i, sew, res);
    }

    rvv_store_dst_buf(cpu, vd, tmp, nregs);
    rvv_charge_beats(cpu, nregs);
    set_vreg_ready(cpu, vd, nregs, lat);
    cpu->vstart = 0u;
    cpu->pc = next_pc;
}

static void rvv_exec_opv(rv_cpu_t *cpu, uint32_t insn, uint64_t next_pc) {
    uint32_t funct3 = (insn >> 12) & 7u;
    switch (funct3) {
        case 7u: rvv_exec_vset(cpu, insn, next_pc); return;
        case 0u:
        case 3u:
        case 4u: rvv_exec_op_iv(cpu, insn, next_pc); return;
        case 2u:
        case 6u: rvv_exec_op_mv(cpu, insn, next_pc); return;
        case 1u:
        case 5u: rvv_exec_op_fv(cpu, insn, next_pc); return;
        default: rvv_unimpl(cpu, insn); return;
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

        case 0x07u: { /* LOAD-FP: FLW / FLD / RVV Vector Loads */
            if (funct3 == 0u || funct3 == 5u || funct3 == 6u || funct3 == 7u) {
                if (!cpu->has_v) { take_trap(cpu, 2u, insn); return; }
                rvv_exec_load_store(cpu, insn, false, next_pc);
                return;
            }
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

        case 0x27u: { /* STORE-FP: FSW / FSD / RVV Vector Stores */
            if (funct3 == 0u || funct3 == 5u || funct3 == 6u || funct3 == 7u) {
                if (!cpu->has_v) { take_trap(cpu, 2u, insn); return; }
                rvv_exec_load_store(cpu, insn, true, next_pc);
                return;
            }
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

        case 0x57u: { /* OP-V: RVV 1.0 */
            if (!cpu->has_v) { take_trap(cpu, 2u, insn); return; }
            rvv_exec_opv(cpu, insn, next_pc);
            return;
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
        if ((req_arch == ARCH_RV64 || req_arch == ARCH_RV64GCV) && !elf64) {
            fprintf(stderr, "rv_cycle_sim: --arch=rv64* requires ELF64 binary\n");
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

    cpu->is_rv64 = (cpu->arch == ARCH_RV64 || cpu->arch == ARCH_RV64GCV);
    cpu->is_rve  = (cpu->arch == ARCH_RV32EC);
    cpu->has_m   = (cpu->arch != ARCH_RV32EC);
    cpu->has_a   = (cpu->arch != ARCH_RV32EC);
    cpu->has_fd  = (cpu->arch != ARCH_RV32EC && cpu->arch != ARCH_RV32IMAC);
    cpu->has_d   = (cpu->arch == ARCH_RV32 || cpu->arch == ARCH_RV64 || cpu->arch == ARCH_RV64GCV);
    cpu->has_v   = (cpu->arch == ARCH_RV64GCV);
    if (cpu->has_v) {
        cpu->vtype = UINT64_C(1) << 63; /* vill=1 on reset */
    }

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
    if (strcmp(s, "rv64gcv") == 0) { *out = ARCH_RV64GCV; return true; }
    return false;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: rv_cycle_sim [--cycles] [--max-steps N] [--arch=auto|rv32ec|rv32imac|rv32imafc|rv32|rv64|rv64gcv] <binary.elf>\n");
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

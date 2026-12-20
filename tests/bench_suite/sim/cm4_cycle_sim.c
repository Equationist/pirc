/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Exact C99 ARM Cortex-M4F (ARMv7E-M Thumb-2 + FPv4-SP/D16) ELF32 Cycle-Accurate Simulator.
 *
 * Timing model: ARM Cortex-M4 Technical Reference Manual (DDI 0439B Table 3-1 & Table 7-1):
 *   - 3-stage pipeline (Fetch / Decode / Execute), branch refill P = 2 cycles
 *   - 1-cycle ALU/shift/bitfield/extend/MUL/SMULL/UMULL; 2-cycle MLA/MLS
 *   - Data-dependent 2..12-cycle SDIV/UDIV
 *   - 2-cycle LDR/STR (1-cycle back-to-back LSU pipelining), (1+N)-cycle LDM/STM/PUSH/POP
 *   - 1-cycle FPv4-SP VADD/VSUB/VMUL/VCVT/VCMP/VABS/VNEG/VMOV; 3-cycle VMLA/VFMA; 14-cycle VDIV/VSQRT
 *   - Full IT-block (ITSTATE) conditional execution, CBZ/CBNZ, TBB/TBH, 16/32-bit Thumb-2
 *   - ARM semihosting (BKPT #0xAB: SYS_WRITEC 0x03, SYS_WRITE0 0x04, SYS_EXIT 0x18, SYS_EXIT_EXTENDED 0x20)
 *   - Peak stack byte tracking
 *
 * Usage:
 *   cm4_cycle_sim [--cycles] [--max-steps N] <binary.elf>
 */

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CM4_FLASH_BASE 0x00000000u
#define CM4_FLASH_SIZE (4u * 1024u * 1024u)
#define CM4_RAM_BASE   0x20000000u
#define CM4_RAM_SIZE   (4u * 1024u * 1024u)
#define CM4_DEFAULT_MAX_STEPS UINT64_C(500000000)

typedef struct {
    uint8_t *flash;
    uint8_t *ram;
    uint32_t r[16];     /* r0..r12, r13=SP, r14=LR, r15=PC */
    uint32_t s[32];     /* FPU single-precision s0..s31 (pairs form d0..d15) */
    uint32_t xpsr;      /* N=31, Z=30, C=29, V=28 */
    uint32_t fpscr;     /* N=31, Z=30, C=29, V=28 */
    uint8_t  itstate;   /* [7:4]=basecond[3:0] with bit4=cond[0], [3:0]=mask */
    uint32_t cpacr;
    bool     excl_valid;
    uint32_t excl_addr;
    bool     prev_lsu;
    uint64_t cycles;
    uint64_t insns;
    uint32_t sp_init;
    uint32_t sp_min;
    bool     halted;
    int      exit_code;
} Cm4State;

static inline bool flag_n(const Cm4State *c) { return (c->xpsr >> 31u) & 1u; }
static inline bool flag_z(const Cm4State *c) { return (c->xpsr >> 30u) & 1u; }
static inline bool flag_c(const Cm4State *c) { return (c->xpsr >> 29u) & 1u; }
static inline bool flag_v(const Cm4State *c) { return (c->xpsr >> 28u) & 1u; }

static inline void set_nz(Cm4State *c, uint32_t v) {
    c->xpsr &= ~(0xC0000000u);
    if (v & 0x80000000u) c->xpsr |= 0x80000000u;
    if (v == 0u)         c->xpsr |= 0x40000000u;
}

static inline void set_c(Cm4State *c, bool carry) {
    if (carry) c->xpsr |= 0x20000000u;
    else       c->xpsr &= ~0x20000000u;
}

static inline void set_v(Cm4State *c, bool ovf) {
    if (ovf) c->xpsr |= 0x10000000u;
    else     c->xpsr &= ~0x10000000u;
}

static inline bool cond_pass(const Cm4State *c, uint32_t cond) {
    bool res = false;
    switch (cond >> 1u) {
        case 0u: res = flag_z(c); break;
        case 1u: res = flag_c(c); break;
        case 2u: res = flag_n(c); break;
        case 3u: res = flag_v(c); break;
        case 4u: res = flag_c(c) && !flag_z(c); break;
        case 5u: res = (flag_n(c) == flag_v(c)); break;
        case 6u: res = !flag_z(c) && (flag_n(c) == flag_v(c)); break;
        default: return true;
    }
    return (cond & 1u) ? !res : res;
}

static inline uint32_t popcnt32(uint32_t x) {
    uint32_t n = 0u;
    while (x) { n += (x & 1u); x >>= 1u; }
    return n;
}

static inline uint32_t clz32(uint32_t x) {
    if (x == 0u) return 32u;
    uint32_t n = 0u;
    while ((x & 0x80000000u) == 0u) { n++; x <<= 1u; }
    return n;
}

static inline uint32_t ror32(uint32_t x, uint32_t n) {
    n &= 31u;
    return n ? ((x >> n) | (x << (32u - n))) : x;
}

static inline int32_t sext32(uint32_t v, unsigned bits) {
    unsigned sh = 32u - bits;
    return (int32_t)(v << sh) >> (int)sh;
}

static inline float u32_to_f32(uint32_t u) { float f; memcpy(&f, &u, 4u); return f; }
static inline uint32_t f32_to_u32(float f) { uint32_t u; memcpy(&u, &f, 4u); return u; }

static inline double get_dreg(const Cm4State *c, uint32_t d) {
    uint64_t u = (uint64_t)c->s[d * 2u] | ((uint64_t)c->s[d * 2u + 1u] << 32u);
    double v;
    memcpy(&v, &u, 8u);
    return v;
}

static inline void set_dreg(Cm4State *c, uint32_t d, double v) {
    uint64_t u = 0u;
    memcpy(&u, &v, 8u);
    c->s[d * 2u]      = (uint32_t)(u & 0xFFFFFFFFu);
    c->s[d * 2u + 1u] = (uint32_t)(u >> 32u);
}

/* Memory access */
static bool mem_rd8(const Cm4State *c, uint32_t a, uint8_t *out) {
    if (a < CM4_FLASH_SIZE) { *out = c->flash[a]; return true; }
    if (a >= CM4_RAM_BASE && a < CM4_RAM_BASE + CM4_RAM_SIZE) { *out = c->ram[a - CM4_RAM_BASE]; return true; }
    if (a >= 0xE000E000u && a < 0xE000F000u) { *out = 0u; return true; }
    return false;
}

static bool mem_wr8(Cm4State *c, uint32_t a, uint8_t v) {
    if (a >= CM4_RAM_BASE && a < CM4_RAM_BASE + CM4_RAM_SIZE) { c->ram[a - CM4_RAM_BASE] = v; return true; }
    if (a >= 0xE000E000u && a < 0xE000F000u) { return true; }
    return false;
}

static bool mem_rd16(const Cm4State *c, uint32_t a, uint16_t *out) {
    uint8_t b0 = 0u, b1 = 0u;
    if (!mem_rd8(c, a, &b0) || !mem_rd8(c, a + 1u, &b1)) return false;
    *out = (uint16_t)((uint16_t)b0 | ((uint16_t)b1 << 8u));
    return true;
}

static bool mem_wr16(Cm4State *c, uint32_t a, uint16_t v) {
    return mem_wr8(c, a, (uint8_t)(v & 0xFFu)) && mem_wr8(c, a + 1u, (uint8_t)(v >> 8u));
}

static bool mem_rd32(const Cm4State *c, uint32_t a, uint32_t *out) {
    if (a == 0xE000ED88u) { *out = c->cpacr; return true; }
    uint16_t lo = 0u, hi = 0u;
    if (!mem_rd16(c, a, &lo) || !mem_rd16(c, a + 2u, &hi)) return false;
    *out = (uint32_t)lo | ((uint32_t)hi << 16u);
    return true;
}

static bool mem_wr32(Cm4State *c, uint32_t a, uint32_t v) {
    if (a == 0xE000ED88u) { c->cpacr = v; return true; }
    return mem_wr16(c, a, (uint16_t)(v & 0xFFFFu)) && mem_wr16(c, a + 2u, (uint16_t)(v >> 16u));
}

static void hardfault(Cm4State *c) {
    c->halted = true;
    c->exit_code = 132;
}

static uint32_t add_with_carry(uint32_t a, uint32_t b, bool cin, bool *cout, bool *vout) {
    uint64_t usum = (uint64_t)a + (uint64_t)b + (cin ? 1u : 0u);
    int64_t  ssum = (int64_t)(int32_t)a + (int64_t)(int32_t)b + (cin ? 1 : 0);
    uint32_t res  = (uint32_t)usum;
    *cout = (usum > 0xFFFFFFFFu);
    *vout = ((int64_t)(int32_t)res != ssum);
    return res;
}

static uint32_t thumb_expand_imm_c(uint32_t imm12, bool carry_in, bool *carry_out) {
    *carry_out = carry_in;
    if ((imm12 >> 10u) == 0u) {
        uint32_t byte = imm12 & 0xFFu;
        switch ((imm12 >> 8u) & 3u) {
            case 0u: return byte;
            case 1u: return (byte << 16u) | byte;
            case 2u: return (byte << 24u) | (byte << 8u);
            default: return (byte << 24u) | (byte << 16u) | (byte << 8u) | byte;
        }
    }
    uint32_t unrot = 0x80u | (imm12 & 0x7Fu);
    uint32_t rot   = (imm12 >> 7u) & 0x1Fu;
    uint32_t res   = ror32(unrot, rot);
    *carry_out = ((res >> 31u) & 1u) != 0u;
    return res;
}

static uint32_t shift_c(uint32_t val, uint32_t type, uint32_t amount, bool carry_in, bool *carry_out) {
    *carry_out = carry_in;
    if (amount == 0u) return val;
    switch (type) {
        case 0u: /* LSL */
            if (amount < 32u) { *carry_out = ((val >> (32u - amount)) & 1u) != 0u; return val << amount; }
            if (amount == 32u) { *carry_out = (val & 1u) != 0u; return 0u; }
            *carry_out = false; return 0u;
        case 1u: /* LSR */
            if (amount < 32u) { *carry_out = ((val >> (amount - 1u)) & 1u) != 0u; return val >> amount; }
            if (amount == 32u) { *carry_out = ((val >> 31u) & 1u) != 0u; return 0u; }
            *carry_out = false; return 0u;
        case 2u: /* ASR */
            if (amount < 32u) { *carry_out = ((val >> (amount - 1u)) & 1u) != 0u; return (uint32_t)((int32_t)val >> amount); }
            *carry_out = ((val >> 31u) & 1u) != 0u;
            return *carry_out ? 0xFFFFFFFFu : 0u;
        default: /* ROR / RRX */
            if (type == 3u && amount == 0u) return val;
            {
                uint32_t r = ror32(val, amount);
                *carry_out = ((r >> 31u) & 1u) != 0u;
                return r;
            }
    }
}

static uint32_t decode_imm_shift(uint32_t type, uint32_t imm5, uint32_t val, bool carry_in, bool *carry_out) {
    if (type == 0u) return shift_c(val, 0u, imm5, carry_in, carry_out);
    if (type == 1u) return shift_c(val, 1u, imm5 == 0u ? 32u : imm5, carry_in, carry_out);
    if (type == 2u) return shift_c(val, 2u, imm5 == 0u ? 32u : imm5, carry_in, carry_out);
    /* RRX if imm5 == 0 else ROR */
    if (imm5 == 0u) {
        *carry_out = (val & 1u) != 0u;
        return ((carry_in ? 1u : 0u) << 31u) | (val >> 1u);
    }
    return shift_c(val, 3u, imm5, carry_in, carry_out);
}

static uint64_t div_cycles(uint32_t num, uint32_t den) {
    if (den == 0u || num < den) return 2u;
    int32_t diff = (int32_t)clz32(den) - (int32_t)clz32(num);
    if (diff < 0) return 2u;
    uint64_t cyc = 2u + (uint64_t)((diff + 4) / 4);
    if (cyc > 12u) cyc = 12u;
    return cyc;
}

static void handle_semihosting(Cm4State *c) {
    uint32_t op = c->r[0];
    uint32_t p  = c->r[1];
    if (op == 0x03u) { /* SYS_WRITEC */
        uint8_t ch = 0u;
        if (mem_rd8(c, p, &ch)) fputc((int)ch, stdout);
        return;
    }
    if (op == 0x04u) { /* SYS_WRITE0 */
        for (;;) {
            uint8_t ch = 0u;
            if (!mem_rd8(c, p++, &ch) || ch == 0u) break;
            fputc((int)ch, stdout);
        }
        return;
    }
    if (op == 0x18u) { /* SYS_EXIT */
        c->halted = true;
        c->exit_code = (p == 0x20026u) ? 0 : 1;
        return;
    }
    if (op == 0x20u) { /* SYS_EXIT_EXTENDED */
        uint32_t sub = 0u;
        (void)mem_rd32(c, p + 4u, &sub);
        c->halted = true;
        c->exit_code = (int)(sub & 0xFFu);
        return;
    }
    hardfault(c);
}

static uint64_t lsu_cyc(Cm4State *c, uint64_t base) {
    uint64_t cyc = (c->prev_lsu && base >= 2u) ? (base - 1u) : base;
    c->prev_lsu = true;
    return cyc;
}

static void write_reg_or_branch(Cm4State *c, uint32_t rd, uint32_t val, uint32_t next_pc) {
    if (rd == 15u) {
        c->r[15] = val & ~1u;
        c->cycles += 3u;
        c->prev_lsu = false;
    } else {
        c->r[rd] = val;
        c->r[15] = next_pc;
    }
}

/* =========================================================================
 * 32-bit Thumb-2 & VFP Execution
 * ========================================================================= */

static void exec_vfp(Cm4State *c, uint16_t hw1, uint16_t hw2, uint32_t pc) {
    uint32_t next_pc = pc + 4u;
    uint32_t op1 = (hw1 >> 4u) & 0x3Fu;
    uint32_t cp  = (hw2 >> 8u) & 0x0Fu; /* 10=single, 11=double */
    bool is_d = (cp == 11u);

    /* VLDR / VSTR / VLDM / VSTM / VPUSH / VPOP: hw1[15:10] == 111011, hw1[9:8] != 11 */
    if ((hw1 & 0xFE00u) == 0xEC00u) {
        uint32_t P = (hw1 >> 8u) & 1u;
        uint32_t U = (hw1 >> 7u) & 1u;
        uint32_t D = (hw1 >> 6u) & 1u;
        uint32_t W = (hw1 >> 5u) & 1u;
        uint32_t L = (hw1 >> 4u) & 1u;
        uint32_t rn = hw1 & 0xFu;
        uint32_t vd = (hw2 >> 12u) & 0xFu;
        uint32_t imm8 = hw2 & 0xFFu;
        uint32_t reg_idx = is_d ? ((D << 4u) | vd) : ((vd << 1u) | D);

        /* VMOV between two core regs and 64-bit / two 32-bit VFP regs: P=0,U=0,D=1,W=0,rn=rt2 */
        if (P == 0u && U == 0u && D == 1u && W == 0u) {
            uint32_t rt  = (hw2 >> 12u) & 0xFu;
            uint32_t rt2 = rn;
            uint32_t M   = (hw2 >> 5u) & 1u;
            uint32_t vm  = hw2 & 0xFu;
            uint32_t to_arm = L;
            if (is_d) {
                uint32_t dm = (M << 4u) | vm;
                if (to_arm) { c->r[rt] = c->s[dm * 2u]; c->r[rt2] = c->s[dm * 2u + 1u]; }
                else        { c->s[dm * 2u] = c->r[rt]; c->s[dm * 2u + 1u] = c->r[rt2]; }
            } else {
                uint32_t sm = (vm << 1u) | M;
                if (to_arm) { c->r[rt] = c->s[sm]; c->r[rt2] = c->s[sm + 1u]; }
                else        { c->s[sm] = c->r[rt]; c->s[sm + 1u] = c->r[rt2]; }
            }
            c->cycles += 1u;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }

        /* VLDR / VSTR: P=1, W=0 */
        if (P == 1u && W == 0u) {
            uint32_t base = (rn == 15u) ? ((pc + 4u) & ~3u) : c->r[rn];
            uint32_t off  = imm8 << 2u;
            uint32_t addr = U ? (base + off) : (base - off);
            if (is_d) {
                if (L) {
                    if (!mem_rd32(c, addr, &c->s[reg_idx * 2u]) ||
                        !mem_rd32(c, addr + 4u, &c->s[reg_idx * 2u + 1u])) { hardfault(c); return; }
                } else {
                    if (!mem_wr32(c, addr, c->s[reg_idx * 2u]) ||
                        !mem_wr32(c, addr + 4u, c->s[reg_idx * 2u + 1u])) { hardfault(c); return; }
                }
                c->cycles += lsu_cyc(c, 3u);
            } else {
                if (L) {
                    if (!mem_rd32(c, addr, &c->s[reg_idx])) { hardfault(c); return; }
                } else {
                    if (!mem_wr32(c, addr, c->s[reg_idx])) { hardfault(c); return; }
                }
                c->cycles += lsu_cyc(c, 2u);
            }
            c->r[15] = next_pc;
            return;
        }

        /* VLDM / VSTM / VPUSH / VPOP */
        uint32_t nwords = imm8;
        uint32_t addr = c->r[rn];
        if (!U) addr -= nwords * 4u;
        uint32_t s_start = is_d ? (reg_idx * 2u) : reg_idx;
        for (uint32_t i = 0u; i < nwords; ++i) {
            if (L) {
                if (!mem_rd32(c, addr + i * 4u, &c->s[s_start + i])) { hardfault(c); return; }
            } else {
                if (!mem_wr32(c, addr + i * 4u, c->s[s_start + i])) { hardfault(c); return; }
            }
        }
        if (W) c->r[rn] = U ? (addr + nwords * 4u) : addr;
        c->cycles += 1u + nwords;
        c->prev_lsu = true;
        c->r[15] = next_pc;
        return;
    }

    /* VFP data processing (hw1[15:8] == 0xEE, hw2[4] == 0) */
    if ((hw1 & 0xFF00u) == 0xEE00u && (hw2 & 0x0010u) == 0u) {
        uint32_t D   = (hw1 >> 6u) & 1u;
        uint32_t opc1 = ((hw1 >> 7u) & 1u) << 3u | ((hw1 >> 4u) & 3u) << 1u;
        (void)opc1;
        uint32_t opc = ((hw1 >> 7u) & 1u) << 3u | ((hw1 >> 4u) & 3u) << 1u | ((hw2 >> 6u) & 1u);
        uint32_t vn  = hw1 & 0xFu;
        uint32_t vd  = (hw2 >> 12u) & 0xFu;
        uint32_t N   = (hw2 >> 7u) & 1u;
        uint32_t M   = (hw2 >> 5u) & 1u;
        uint32_t vm  = hw2 & 0xFu;
        uint32_t sd  = is_d ? ((D << 4u) | vd) : ((vd << 1u) | D);
        uint32_t sn  = is_d ? ((N << 4u) | vn) : ((vn << 1u) | N);
        uint32_t sm  = is_d ? ((M << 4u) | vm) : ((vm << 1u) | M);
        uint32_t op_hi = ((hw1 >> 4u) & 0xFu) & ~0x4u; /* bits [7,5,4] */
        uint32_t op3   = (hw2 >> 6u) & 1u;
        (void)opc; (void)op1;

        uint64_t cyc = 1u;
        if (op_hi == 0x0u) { /* VMLA / VMLS */
            if (is_d) { double a = get_dreg(c, sn), b = get_dreg(c, sm), acc = get_dreg(c, sd); set_dreg(c, sd, op3 ? (acc - a * b) : (acc + a * b)); cyc = 3u; }
            else      { float a = u32_to_f32(c->s[sn]), b = u32_to_f32(c->s[sm]), acc = u32_to_f32(c->s[sd]); c->s[sd] = f32_to_u32(op3 ? (acc - a * b) : (acc + a * b)); cyc = 3u; }
        } else if (op_hi == 0x1u) { /* VNMLS / VNMLA */
            if (is_d) { double a = get_dreg(c, sn), b = get_dreg(c, sm), acc = get_dreg(c, sd); set_dreg(c, sd, op3 ? (-(acc + a * b)) : (-acc + a * b)); cyc = 3u; }
            else      { float a = u32_to_f32(c->s[sn]), b = u32_to_f32(c->s[sm]), acc = u32_to_f32(c->s[sd]); c->s[sd] = f32_to_u32(op3 ? (-(acc + a * b)) : (-acc + a * b)); cyc = 3u; }
        } else if (op_hi == 0x2u) { /* VMUL / VNMUL */
            if (is_d) { double r = get_dreg(c, sn) * get_dreg(c, sm); set_dreg(c, sd, op3 ? -r : r); cyc = 3u; }
            else      { float r = u32_to_f32(c->s[sn]) * u32_to_f32(c->s[sm]); c->s[sd] = f32_to_u32(op3 ? -r : r); cyc = 1u; }
        } else if (op_hi == 0x3u) { /* VADD / VSUB */
            if (is_d) { set_dreg(c, sd, op3 ? (get_dreg(c, sn) - get_dreg(c, sm)) : (get_dreg(c, sn) + get_dreg(c, sm))); cyc = 2u; }
            else      { c->s[sd] = f32_to_u32(op3 ? (u32_to_f32(c->s[sn]) - u32_to_f32(c->s[sm])) : (u32_to_f32(c->s[sn]) + u32_to_f32(c->s[sm]))); cyc = 1u; }
        } else if (op_hi == 0x8u) { /* VDIV */
            if (is_d) { set_dreg(c, sd, get_dreg(c, sn) / get_dreg(c, sm)); cyc = 28u; }
            else      { c->s[sd] = f32_to_u32(u32_to_f32(c->s[sn]) / u32_to_f32(c->s[sm])); cyc = 14u; }
        } else if (op_hi == 0x9u) { /* VFNMA / VFNMS */
            if (is_d) { double a = get_dreg(c, sn), b = get_dreg(c, sm), acc = get_dreg(c, sd); set_dreg(c, sd, op3 ? fma(-a, b, -acc) : fma(a, b, -acc)); cyc = 3u; }
            else      { float a = u32_to_f32(c->s[sn]), b = u32_to_f32(c->s[sm]), acc = u32_to_f32(c->s[sd]); c->s[sd] = f32_to_u32(op3 ? fmaf(-a, b, -acc) : fmaf(a, b, -acc)); cyc = 3u; }
        } else if (op_hi == 0xAu) { /* VFMA / VFMS */
            if (is_d) { double a = get_dreg(c, sn), b = get_dreg(c, sm), acc = get_dreg(c, sd); set_dreg(c, sd, op3 ? fma(-a, b, acc) : fma(a, b, acc)); cyc = 3u; }
            else      { float a = u32_to_f32(c->s[sn]), b = u32_to_f32(c->s[sm]), acc = u32_to_f32(c->s[sd]); c->s[sd] = f32_to_u32(op3 ? fmaf(-a, b, acc) : fmaf(a, b, acc)); cyc = 3u; }
        } else if (op_hi == 0xBu) {
            if (op3 == 0u) { /* VMOV immediate */
                uint32_t imm8 = (vn << 4u) | vm;
                uint32_t sign = (imm8 >> 7u) & 1u;
                uint32_t b6   = (imm8 >> 6u) & 1u;
                if (is_d) {
                    uint64_t exp = ((b6 ^ 1u) << 10u) | (b6 ? 0x3FCu : 0x000u) | ((imm8 >> 4u) & 3u);
                    uint64_t bits = ((uint64_t)sign << 63u) | (exp << 52u) | ((uint64_t)(imm8 & 0xFu) << 48u);
                    double dv; memcpy(&dv, &bits, 8u); set_dreg(c, sd, dv);
                } else {
                    uint32_t exp = ((b6 ^ 1u) << 7u) | (b6 ? 0x7Cu : 0x00u) | ((imm8 >> 4u) & 3u);
                    c->s[sd] = (sign << 31u) | (exp << 23u) | ((imm8 & 0xFu) << 19u);
                }
            } else { /* Other VFP single-operand / VCMP / VCVT / VSQRT */
                uint32_t opc2 = vn;
                uint32_t opc3_hi = (hw2 >> 7u) & 1u;
                if (opc2 == 0u) {
                    if (opc3_hi == 0u) { /* VMOV reg */
                        if (is_d) set_dreg(c, sd, get_dreg(c, sm));
                        else      c->s[sd] = c->s[sm];
                    } else { /* VABS */
                        if (is_d) set_dreg(c, sd, fabs(get_dreg(c, sm)));
                        else      c->s[sd] = c->s[sm] & 0x7FFFFFFFu;
                    }
                } else if (opc2 == 1u) {
                    if (opc3_hi == 0u) { /* VNEG */
                        if (is_d) set_dreg(c, sd, -get_dreg(c, sm));
                        else      c->s[sd] = c->s[sm] ^ 0x80000000u;
                    } else { /* VSQRT */
                        if (is_d) { set_dreg(c, sd, sqrt(get_dreg(c, sm))); cyc = 28u; }
                        else      { c->s[sd] = f32_to_u32(sqrtf(u32_to_f32(c->s[sm]))); cyc = 14u; }
                    }
                } else if (opc2 == 4u || opc2 == 5u) { /* VCMP / VCMPE (reg or #0.0) */
                    bool cmp_zero = (opc2 == 5u);
                    double a = is_d ? get_dreg(c, sd) : (double)u32_to_f32(c->s[sd]);
                    double b = cmp_zero ? 0.0 : (is_d ? get_dreg(c, sm) : (double)u32_to_f32(c->s[sm]));
                    uint32_t nzcv = 0u;
                    if (isnan(a) || isnan(b)) nzcv = 0x30000000u; /* C=1, V=1 */
                    else if (a == b)          nzcv = 0x60000000u; /* Z=1, C=1 */
                    else if (a < b)           nzcv = 0x80000000u; /* N=1 */
                    else                      nzcv = 0x20000000u; /* C=1 */
                    c->fpscr = (c->fpscr & 0x0FFFFFFFu) | nzcv;
                } else if (opc2 == 7u && opc3_hi == 1u) { /* VCVT f64<->f32 */
                    if (is_d) { /* VCVT.F32.F64 Sd, Dm */
                        uint32_t sd_s = (vd << 1u) | D;
                        c->s[sd_s] = f32_to_u32((float)get_dreg(c, sm));
                    } else { /* VCVT.F64.F32 Dd, Sm */
                        uint32_t dd = (D << 4u) | vd;
                        set_dreg(c, dd, (double)u32_to_f32(c->s[sm]));
                    }
                } else if (opc2 == 8u) { /* VCVT.{F32,F64}.{S32,U32} */
                    uint32_t sm_s = (vm << 1u) | M;
                    bool is_signed = (opc3_hi != 0u);
                    double v = is_signed ? (double)(int32_t)c->s[sm_s] : (double)c->s[sm_s];
                    if (is_d) set_dreg(c, sd, v);
                    else      c->s[sd] = f32_to_u32((float)v);
                } else if (opc2 == 12u || opc2 == 13u) { /* VCVT.{U32,S32}.{F32,F64} */
                    uint32_t sd_s = (vd << 1u) | D;
                    bool is_signed = (opc2 == 13u);
                    double v = is_d ? get_dreg(c, sm) : (double)u32_to_f32(c->s[sm]);
                    if (isnan(v)) {
                        c->s[sd_s] = 0u;
                    } else if (is_signed) {
                        if (v >= 2147483647.0) c->s[sd_s] = 0x7FFFFFFFu;
                        else if (v <= -2147483648.0) c->s[sd_s] = 0x80000000u;
                        else c->s[sd_s] = (uint32_t)(int32_t)v;
                    } else {
                        if (v <= 0.0) c->s[sd_s] = 0u;
                        else if (v >= 4294967295.0) c->s[sd_s] = 0xFFFFFFFFu;
                        else c->s[sd_s] = (uint32_t)v;
                    }
                } else {
                    hardfault(c); return;
                }
            }
        } else {
            hardfault(c); return;
        }
        c->cycles += cyc;
        c->prev_lsu = false;
        c->r[15] = next_pc;
        return;
    }

    /* VFP register transfer (VMOV Rt <-> Sn, VMRS APSR_nzcv, FPSCR): hw1[15:8]==0xEE, hw2[4]==1 */
    if ((hw1 & 0xFF00u) == 0xEE00u && (hw2 & 0x0010u) != 0u) {
        uint32_t L = (hw1 >> 4u) & 1u;
        uint32_t opc1 = (hw1 >> 5u) & 7u;
        uint32_t vn = hw1 & 0xFu;
        uint32_t rt = (hw2 >> 12u) & 0xFu;
        uint32_t N  = (hw2 >> 7u) & 1u;
        if (opc1 == 7u && L == 1u && vn == 1u) { /* VMRS */
            if (rt == 15u) c->xpsr = (c->xpsr & 0x0FFFFFFFu) | (c->fpscr & 0xF0000000u);
            else           c->r[rt] = c->fpscr;
        } else if (opc1 == 7u && L == 0u && vn == 1u) { /* VMSR */
            c->fpscr = c->r[rt];
        } else if (opc1 == 0u) { /* VMOV Rt <-> Sn */
            uint32_t sn = (vn << 1u) | N;
            if (L) c->r[rt] = c->s[sn];
            else   c->s[sn] = c->r[rt];
        } else {
            hardfault(c); return;
        }
        c->cycles += 1u;
        c->prev_lsu = false;
        c->r[15] = next_pc;
        return;
    }

    hardfault(c);
}

static void exec_thumb32(Cm4State *c, uint16_t hw1, uint16_t hw2, uint32_t pc) {
    uint32_t next_pc = pc + 4u;
    uint32_t op1 = (hw1 >> 11u) & 3u;
    uint32_t op2 = (hw1 >> 4u) & 0x7Fu;
    uint32_t op  = (hw2 >> 15u) & 1u;

    /* Coprocessor / VFP (op1 == 3 && op2[6] == 1 && (hw2[11:8]==10 || 11)) */
    if ((hw1 & 0xEC00u) == 0xEC00u) {
        exec_vfp(c, hw1, hw2, pc);
        return;
    }

    /* ---- op1 == 1: Load/store multiple, dual/exclusive, data-proc shifted reg ---- */
    if (op1 == 1u) {
        if ((op2 & 0x64u) == 0x00u) { /* LDMIA/STMIA/LDMDB/STMDB/PUSH.W/POP.W */
            uint32_t sub = (hw1 >> 7u) & 3u; /* 1=IA, 2=DB */
            uint32_t W   = (hw1 >> 5u) & 1u;
            uint32_t L   = (hw1 >> 4u) & 1u;
            uint32_t rn  = hw1 & 0xFu;
            uint32_t mask = hw2;
            uint32_t n = popcnt32(mask);
            uint32_t addr = (sub == 2u) ? (c->r[rn] - n * 4u) : c->r[rn];
            uint32_t start_addr = addr;
            bool wrote_pc = false;
            for (uint32_t r = 0u; r < 16u; ++r) {
                if ((mask >> r) & 1u) {
                    if (L) {
                        uint32_t v = 0u;
                        if (!mem_rd32(c, addr, &v)) { hardfault(c); return; }
                        if (r == 15u) { c->r[15] = v & ~1u; wrote_pc = true; }
                        else c->r[r] = v;
                    } else {
                        if (!mem_wr32(c, addr, c->r[r])) { hardfault(c); return; }
                    }
                    addr += 4u;
                }
            }
            if (W && !(L && ((mask >> rn) & 1u))) {
                c->r[rn] = (sub == 2u) ? start_addr : addr;
            }
            c->cycles += 1u + n + (wrote_pc ? 2u : 0u);
            c->prev_lsu = !wrote_pc;
            if (!wrote_pc) c->r[15] = next_pc;
            return;
        }
        if ((op2 & 0x64u) == 0x04u) { /* LDRD/STRD, LDREX/STREX, TBB/TBH */
            uint32_t P = (hw1 >> 8u) & 1u;
            uint32_t U = (hw1 >> 7u) & 1u;
            uint32_t W = (hw1 >> 5u) & 1u;
            uint32_t L = (hw1 >> 4u) & 1u;
            uint32_t rn = hw1 & 0xFu;
            uint32_t rt = (hw2 >> 12u) & 0xFu;
            uint32_t rt2 = (hw2 >> 8u) & 0xFu;
            if (P == 0u && U == 1u && W == 0u) {
                /* LDREXB/H, STREXB/H, TBB, TBH */
                uint32_t sub = (hw2 >> 4u) & 0xFu;
                uint32_t rm  = hw2 & 0xFu;
                if (L == 1u && (sub == 0u || sub == 1u)) { /* TBB / TBH */
                    uint32_t base = (rn == 15u) ? (pc + 4u) : c->r[rn];
                    uint32_t off = 0u;
                    if (sub == 0u) { uint8_t b = 0u; if (!mem_rd8(c, base + c->r[rm], &b)) { hardfault(c); return; } off = b; }
                    else           { uint16_t h = 0u; if (!mem_rd16(c, base + (c->r[rm] << 1u), &h)) { hardfault(c); return; } off = h; }
                    c->r[15] = (pc + 4u) + (off << 1u);
                    c->cycles += 4u;
                    c->prev_lsu = false;
                    return;
                }
                if (sub == 4u || sub == 5u) { /* LDREXB/H, STREXB/H */
                    uint32_t addr = c->r[rn];
                    if (L) {
                        c->excl_valid = true; c->excl_addr = addr;
                        if (sub == 4u) { uint8_t b = 0u; if (!mem_rd8(c, addr, &b)) { hardfault(c); return; } c->r[rt] = b; }
                        else           { uint16_t h = 0u; if (!mem_rd16(c, addr, &h)) { hardfault(c); return; } c->r[rt] = h; }
                    } else {
                        uint32_t rd = hw2 & 0xFu;
                        if (c->excl_valid && c->excl_addr == addr) {
                            if (sub == 4u) (void)mem_wr8(c, addr, (uint8_t)c->r[rt]);
                            else           (void)mem_wr16(c, addr, (uint16_t)c->r[rt]);
                            c->r[rd] = 0u; c->excl_valid = false;
                        } else { c->r[rd] = 1u; }
                    }
                    c->cycles += lsu_cyc(c, 2u);
                    c->r[15] = next_pc;
                    return;
                }
            }
            if (P == 0u && U == 0u && W == 1u) { /* LDREX / STREX (32-bit) */
                uint32_t imm = (hw2 & 0xFFu) << 2u;
                uint32_t addr = c->r[rn] + imm;
                if (L) {
                    c->excl_valid = true; c->excl_addr = addr;
                    if (!mem_rd32(c, addr, &c->r[rt])) { hardfault(c); return; }
                } else {
                    if (c->excl_valid && c->excl_addr == addr) {
                        if (!mem_wr32(c, addr, c->r[rt])) { hardfault(c); return; }
                        c->r[rt2] = 0u; c->excl_valid = false;
                    } else { c->r[rt2] = 1u; }
                }
                c->cycles += lsu_cyc(c, 2u);
                c->r[15] = next_pc;
                return;
            }
            /* LDRD / STRD */
            uint32_t base = (rn == 15u) ? ((pc + 4u) & ~3u) : c->r[rn];
            uint32_t off = (hw2 & 0xFFu) << 2u;
            uint32_t off_addr = U ? (base + off) : (base - off);
            uint32_t addr = P ? off_addr : base;
            if (L) {
                if (!mem_rd32(c, addr, &c->r[rt]) || !mem_rd32(c, addr + 4u, &c->r[rt2])) { hardfault(c); return; }
            } else {
                if (!mem_wr32(c, addr, c->r[rt]) || !mem_wr32(c, addr + 4u, c->r[rt2])) { hardfault(c); return; }
            }
            if (W) c->r[rn] = off_addr;
            c->cycles += lsu_cyc(c, 3u);
            c->r[15] = next_pc;
            return;
        }
        if ((op2 & 0x60u) == 0x20u) { /* Data-processing (shifted register) */
            uint32_t dp_op = (hw1 >> 5u) & 0xFu;
            bool S  = ((hw1 >> 4u) & 1u) != 0u;
            uint32_t rn = hw1 & 0xFu;
            uint32_t rd = (hw2 >> 8u) & 0xFu;
            uint32_t rm = hw2 & 0xFu;
            uint32_t imm5 = (((hw2 >> 12u) & 7u) << 2u) | ((hw2 >> 6u) & 3u);
            uint32_t stype = (hw2 >> 4u) & 3u;
            bool sc = flag_c(c);
            uint32_t shv = decode_imm_shift(stype, imm5, c->r[rm], flag_c(c), &sc);
            uint32_t rnv = (rn == 15u) ? (pc + 4u) : c->r[rn];
            uint32_t res = 0u;
            bool cout = sc, vout = flag_v(c), set_cv = false, write_rd = (rd != 15u);

            switch (dp_op) {
                case 0u:  res = rnv & shv; break; /* AND / TST */
                case 1u:  res = rnv & ~shv; break; /* BIC */
                case 2u:  res = (rn == 15u) ? shv : (rnv | shv); break; /* ORR / MOV */
                case 3u:  res = (rn == 15u) ? ~shv : (rnv | ~shv); break; /* ORN / MVN */
                case 4u:  res = rnv ^ shv; break; /* EOR / TEQ */
                case 6u: { /* PKHBT / PKHTB */
                    bool tb = ((hw2 >> 5u) & 1u) != 0u;
                    res = tb ? ((rnv & 0xFFFF0000u) | (shv & 0xFFFFu))
                             : ((rnv & 0xFFFFu) | (shv & 0xFFFF0000u));
                    S = false;
                    break;
                }
                case 8u:  res = add_with_carry(rnv, shv, false, &cout, &vout); set_cv = true; break; /* ADD/CMN */
                case 10u: res = add_with_carry(rnv, shv, flag_c(c), &cout, &vout); set_cv = true; break; /* ADC */
                case 11u: res = add_with_carry(rnv, ~shv, flag_c(c), &cout, &vout); set_cv = true; break; /* SBC */
                case 13u: res = add_with_carry(rnv, ~shv, true, &cout, &vout); set_cv = true; break; /* SUB/CMP */
                case 14u: res = add_with_carry(~rnv, shv, true, &cout, &vout); set_cv = true; break; /* RSB */
                default: hardfault(c); return;
            }
            if (write_rd) c->r[rd] = res;
            if (S) {
                set_nz(c, res);
                set_c(c, cout);
                if (set_cv) set_v(c, vout);
            }
            c->cycles += 1u;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }
    }

    /* ---- op1 == 2: Data-proc (modified imm / plain imm) and Branches/Misc ---- */
    if (op1 == 2u) {
        if (op == 0u) {
            uint32_t i_bit = (hw1 >> 10u) & 1u;
            uint32_t imm3  = (hw2 >> 12u) & 7u;
            uint32_t rd    = (hw2 >> 8u) & 0xFu;
            uint32_t imm8  = hw2 & 0xFFu;
            uint32_t rn    = hw1 & 0xFu;

            if ((hw1 & 0x0200u) == 0u) { /* Data-processing (modified immediate) */
                uint32_t dp_op = (hw1 >> 5u) & 0xFu;
                bool S = ((hw1 >> 4u) & 1u) != 0u;
                uint32_t imm12 = (i_bit << 11u) | (imm3 << 8u) | imm8;
                bool cout = flag_c(c), vout = flag_v(c), set_cv = false;
                uint32_t imm = thumb_expand_imm_c(imm12, flag_c(c), &cout);
                uint32_t rnv = c->r[rn];
                uint32_t res = 0u;
                switch (dp_op) {
                    case 0u:  res = rnv & imm; break;
                    case 1u:  res = rnv & ~imm; break;
                    case 2u:  res = (rn == 15u) ? imm : (rnv | imm); break;
                    case 3u:  res = (rn == 15u) ? ~imm : (rnv | ~imm); break;
                    case 4u:  res = rnv ^ imm; break;
                    case 8u:  res = add_with_carry(rnv, imm, false, &cout, &vout); set_cv = true; break;
                    case 10u: res = add_with_carry(rnv, imm, flag_c(c), &cout, &vout); set_cv = true; break;
                    case 11u: res = add_with_carry(rnv, ~imm, flag_c(c), &cout, &vout); set_cv = true; break;
                    case 13u: res = add_with_carry(rnv, ~imm, true, &cout, &vout); set_cv = true; break;
                    case 14u: res = add_with_carry(~rnv, imm, true, &cout, &vout); set_cv = true; break;
                    default: hardfault(c); return;
                }
                if (rd != 15u) c->r[rd] = res;
                if (S) { set_nz(c, res); set_c(c, cout); if (set_cv) set_v(c, vout); }
                c->cycles += 1u;
                c->prev_lsu = false;
                c->r[15] = next_pc;
                return;
            }
            /* Data-processing (plain binary immediate): ADDW, SUBW, MOVW, MOVT, SSAT, USAT, SBFX, UBFX, BFI, BFC */
            uint32_t sub = (hw1 >> 4u) & 0x1Fu;
            if (sub == 0x04u) { /* MOVW */
                uint32_t imm16 = (rn << 12u) | (i_bit << 11u) | (imm3 << 8u) | imm8;
                c->r[rd] = imm16;
            } else if (sub == 0x0Cu) { /* MOVT */
                uint32_t imm16 = (rn << 12u) | (i_bit << 11u) | (imm3 << 8u) | imm8;
                c->r[rd] = (c->r[rd] & 0xFFFFu) | (imm16 << 16u);
            } else if (sub == 0x00u || sub == 0x0Au) { /* ADDW / SUBW / ADR */
                uint32_t imm12 = (i_bit << 11u) | (imm3 << 8u) | imm8;
                uint32_t base = (rn == 15u) ? ((pc + 4u) & ~3u) : c->r[rn];
                c->r[rd] = (sub == 0x00u) ? (base + imm12) : (base - imm12);
            } else if (sub == 0x14u || sub == 0x1Cu) { /* SBFX / UBFX */
                uint32_t lsbit = (imm3 << 2u) | ((hw2 >> 6u) & 3u);
                uint32_t wm1   = hw2 & 0x1Fu;
                uint32_t w     = wm1 + 1u;
                uint32_t bits  = (c->r[rn] >> lsbit) & ((w >= 32u) ? 0xFFFFFFFFu : ((1u << w) - 1u));
                c->r[rd] = (sub == 0x14u) ? (uint32_t)sext32(bits, w) : bits;
            } else if (sub == 0x16u) { /* BFI / BFC */
                uint32_t lsbit = (imm3 << 2u) | ((hw2 >> 6u) & 3u);
                uint32_t msbit = hw2 & 0x1Fu;
                uint32_t w = msbit - lsbit + 1u;
                uint32_t mask = ((w >= 32u) ? 0xFFFFFFFFu : ((1u << w) - 1u)) << lsbit;
                uint32_t src = (rn == 15u) ? 0u : ((c->r[rn] << lsbit) & mask);
                c->r[rd] = (c->r[rd] & ~mask) | src;
            } else if (sub == 0x10u || sub == 0x12u || sub == 0x18u || sub == 0x1Au) { /* SSAT / USAT */
                uint32_t sat_imm = hw2 & 0x1Fu;
                uint32_t sh = (imm3 << 2u) | ((hw2 >> 6u) & 3u);
                bool is_asr = ((sub & 2u) != 0u);
                bool is_u   = ((sub & 8u) != 0u);
                int32_t v = is_asr ? ((int32_t)c->r[rn] >> (sh ? sh : 0u)) : (int32_t)(c->r[rn] << sh);
                if (is_u) {
                    int32_t hi = (sat_imm >= 31u) ? INT32_MAX : (int32_t)((1u << sat_imm) - 1u);
                    if (v < 0) v = 0; else if (v > hi) v = hi;
                    c->r[rd] = (uint32_t)v;
                } else {
                    int32_t hi = (int32_t)((1u << sat_imm) - 1u);
                    int32_t lo = -(int32_t)(1u << sat_imm);
                    if (v < lo) v = lo; else if (v > hi) v = hi;
                    c->r[rd] = (uint32_t)v;
                }
            } else {
                hardfault(c); return;
            }
            c->cycles += 1u;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }

        /* Branches and miscellaneous control (op == 1) */
        uint32_t op2_b = (hw2 >> 12u) & 7u;
        if ((op2_b & 5u) == 0u) {
            if ((op2 & 0x38u) == 0x38u) { /* Misc control: DSB, DMB, ISB, NOP, MSR, MRS, UDF */
                if ((hw1 & 0xFFF0u) == 0xF3B0u && (hw2 & 0xFF00u) == 0x8F00u) {
                    /* DSB / DMB / ISB */
                    c->cycles += 2u; c->prev_lsu = false; c->r[15] = next_pc; return;
                }
                if ((hw1 & 0xFFE0u) == 0xF380u) { /* MSR */
                    c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
                }
                if ((hw1 & 0xFFF0u) == 0xF3E0u) { /* MRS */
                    uint32_t rd = (hw2 >> 8u) & 0xFu;
                    c->r[rd] = c->xpsr;
                    c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
                }
                if (hw1 == 0xF3AFu && (hw2 & 0xFF00u) == 0x8000u) { /* NOP.W / hints */
                    c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
                }
                if ((hw1 & 0xFFF0u) == 0xF7F0u && (hw2 & 0xF000u) == 0xA000u) { /* UDF.W */
                    hardfault(c); return;
                }
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            /* B<cond>.W (T3) */
            uint32_t cond = (hw1 >> 6u) & 0xFu;
            if (cond_pass(c, cond)) {
                uint32_t S  = (hw1 >> 10u) & 1u;
                uint32_t J1 = (hw2 >> 13u) & 1u;
                uint32_t J2 = (hw2 >> 11u) & 1u;
                uint32_t imm6 = hw1 & 0x3Fu;
                uint32_t imm11 = hw2 & 0x7FFu;
                uint32_t off = (S << 20u) | (J2 << 19u) | (J1 << 18u) | (imm6 << 12u) | (imm11 << 1u);
                c->r[15] = (pc + 4u) + (uint32_t)sext32(off, 21u);
                c->cycles += 3u;
            } else {
                c->r[15] = next_pc;
                c->cycles += 1u;
            }
            c->prev_lsu = false;
            return;
        }
        if ((op2_b & 5u) == 1u || (op2_b & 5u) == 5u) { /* B.W (T4) or BL (T1) */
            bool is_bl = ((op2_b & 4u) != 0u);
            uint32_t S  = (hw1 >> 10u) & 1u;
            uint32_t J1 = (hw2 >> 13u) & 1u;
            uint32_t J2 = (hw2 >> 11u) & 1u;
            uint32_t I1 = ~(J1 ^ S) & 1u;
            uint32_t I2 = ~(J2 ^ S) & 1u;
            uint32_t imm10 = hw1 & 0x3FFu;
            uint32_t imm11 = hw2 & 0x7FFu;
            uint32_t off = (S << 24u) | (I1 << 23u) | (I2 << 22u) | (imm10 << 12u) | (imm11 << 1u);
            if (is_bl) c->r[14] = next_pc | 1u;
            c->r[15] = (pc + 4u) + (uint32_t)sext32(off, 25u);
            c->cycles += 3u;
            c->prev_lsu = false;
            return;
        }
        hardfault(c);
        return;
    }

    /* ---- op1 == 3: Single loads/stores, Data-proc (register), Multiply, Divide ---- */
    if (op1 == 3u) {
        if ((op2 & 0x71u) == 0x00u) { /* Store single data item (STRB/STRH/STR .W) */
            uint32_t sz = (hw1 >> 5u) & 3u; /* 0=B, 1=H, 2=W */
            uint32_t rn = hw1 & 0xFu;
            uint32_t rt = (hw2 >> 12u) & 0xFu;
            uint32_t addr = 0u;
            bool wb = false;
            uint32_t wb_val = 0u;
            if ((hw1 & 0x0080u) != 0u) { /* STR Rt, [Rn, #imm12] */
                addr = c->r[rn] + (hw2 & 0xFFFu);
            } else if ((hw2 & 0x0800u) != 0u) { /* imm8 pre/post/unpriv */
                uint32_t P = (hw2 >> 10u) & 1u;
                uint32_t U = (hw2 >> 9u) & 1u;
                uint32_t W = (hw2 >> 8u) & 1u;
                uint32_t imm8 = hw2 & 0xFFu;
                uint32_t off_a = U ? (c->r[rn] + imm8) : (c->r[rn] - imm8);
                addr = P ? off_a : c->r[rn];
                if (W) { wb = true; wb_val = off_a; }
            } else { /* register offset: STR Rt, [Rn, Rm, LSL #imm2] */
                uint32_t rm = hw2 & 0xFu;
                uint32_t sh = (hw2 >> 4u) & 3u;
                addr = c->r[rn] + (c->r[rm] << sh);
            }
            bool ok = (sz == 0u) ? mem_wr8(c, addr, (uint8_t)c->r[rt])
                    : (sz == 1u) ? mem_wr16(c, addr, (uint16_t)c->r[rt])
                                 : mem_wr32(c, addr, c->r[rt]);
            if (!ok) { hardfault(c); return; }
            if (wb) c->r[rn] = wb_val;
            c->cycles += lsu_cyc(c, 2u);
            c->r[15] = next_pc;
            return;
        }
        if ((op2 & 0x67u) == 0x01u || (op2 & 0x67u) == 0x03u || (op2 & 0x67u) == 0x05u) {
            /* Load byte/halfword/word (LDR/LDRB/LDRH/LDRSB/LDRSH .W, literal, reg, imm12, imm8) */
            uint32_t sz = (hw1 >> 5u) & 3u; /* 0=B, 1=H, 2=W */
            bool is_s   = ((hw1 >> 8u) & 1u) != 0u;
            uint32_t rn = hw1 & 0xFu;
            uint32_t rt = (hw2 >> 12u) & 0xFu;
            if (rt == 15u && sz < 2u) { /* PLD/PLI hint */
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            uint32_t addr = 0u;
            bool wb = false;
            uint32_t wb_val = 0u;
            if (rn == 15u) { /* PC-relative literal */
                uint32_t base = (pc + 4u) & ~3u;
                uint32_t imm12 = hw2 & 0xFFFu;
                addr = ((hw1 >> 7u) & 1u) ? (base + imm12) : (base - imm12);
            } else if ((hw1 & 0x0080u) != 0u) { /* imm12 */
                addr = c->r[rn] + (hw2 & 0xFFFu);
            } else if ((hw2 & 0x0800u) != 0u) { /* imm8 pre/post */
                uint32_t P = (hw2 >> 10u) & 1u;
                uint32_t U = (hw2 >> 9u) & 1u;
                uint32_t W = (hw2 >> 8u) & 1u;
                uint32_t imm8 = hw2 & 0xFFu;
                uint32_t off_a = U ? (c->r[rn] + imm8) : (c->r[rn] - imm8);
                addr = P ? off_a : c->r[rn];
                if (W) { wb = true; wb_val = off_a; }
            } else { /* register offset */
                uint32_t rm = hw2 & 0xFu;
                uint32_t sh = (hw2 >> 4u) & 3u;
                addr = c->r[rn] + (c->r[rm] << sh);
            }
            uint32_t val = 0u;
            if (sz == 0u) {
                uint8_t b = 0u;
                if (!mem_rd8(c, addr, &b)) { hardfault(c); return; }
                val = is_s ? (uint32_t)(int32_t)(int8_t)b : (uint32_t)b;
            } else if (sz == 1u) {
                uint16_t h = 0u;
                if (!mem_rd16(c, addr, &h)) { hardfault(c); return; }
                val = is_s ? (uint32_t)(int32_t)(int16_t)h : (uint32_t)h;
            } else {
                if (!mem_rd32(c, addr, &val)) { hardfault(c); return; }
            }
            if (wb) c->r[rn] = wb_val;
            if (rt == 15u) {
                c->r[15] = val & ~1u;
                c->cycles += 4u;
                c->prev_lsu = false;
            } else {
                c->r[rt] = val;
                c->cycles += lsu_cyc(c, 2u);
                c->r[15] = next_pc;
            }
            return;
        }
        if ((op2 & 0x70u) == 0x20u) { /* Data-processing (register): shifts, extends, REV, RBIT, CLZ */
            uint32_t d_op1 = (hw1 >> 4u) & 0xFu;
            uint32_t rn    = hw1 & 0xFu;
            uint32_t rd    = (hw2 >> 8u) & 0xFu;
            uint32_t d_op2 = (hw2 >> 4u) & 0xFu;
            uint32_t rm    = hw2 & 0xFu;
            if ((d_op1 & 0x8u) == 0u && d_op2 == 0u) { /* LSL/LSR/ASR/ROR .W (register) */
                uint32_t stype = (d_op1 >> 1u) & 3u;
                bool S = (d_op1 & 1u) != 0u;
                bool cout = flag_c(c);
                uint32_t res = shift_c(c->r[rn], stype, c->r[rm] & 0xFFu, flag_c(c), &cout);
                c->r[rd] = res;
                if (S) { set_nz(c, res); set_c(c, cout); }
            } else if (d_op1 <= 5u && (d_op2 & 0x8u) != 0u) { /* SXTH/UXTH/SXTB/UXTB/SXTAB/UXTAB/SXTAH/UXTAH */
                uint32_t rot = ((d_op2 & 3u) << 3u);
                uint32_t v = ror32(c->r[rm], rot);
                uint32_t ext = 0u;
                if (d_op1 == 0u)      ext = (uint32_t)(int32_t)(int16_t)(v & 0xFFFFu);
                else if (d_op1 == 1u) ext = v & 0xFFFFu;
                else if (d_op1 == 4u) ext = (uint32_t)(int32_t)(int8_t)(v & 0xFFu);
                else if (d_op1 == 5u) ext = v & 0xFFu;
                else { hardfault(c); return; }
                c->r[rd] = (rn == 15u) ? ext : (c->r[rn] + ext);
            } else if ((d_op1 & 0x8u) != 0u && (d_op2 & 0x8u) == 0u &&
                       (d_op1 == 0x8u || d_op1 == 0x9u || d_op1 == 0xCu || d_op1 == 0xDu)) {
                /* Parallel ADD16/SUB16/ADD8/SUB8 (S/Q/SH/U/UQ/UH) */
                bool is_sub = (d_op1 == 0xCu || d_op1 == 0xDu);
                bool is_16  = (d_op1 == 0x9u || d_op1 == 0xDu);
                bool is_u   = (d_op2 & 4u) != 0u;
                uint32_t mode = d_op2 & 3u; /* 0=wrap, 1=sat, 2=halving */
                if (mode == 3u) { hardfault(c); return; }
                uint32_t a = c->r[rn], b = c->r[rm], res = 0u;
                if (is_16) {
                    for (unsigned lane = 0u; lane < 2u; ++lane) {
                        uint32_t sh = lane * 16u;
                        int32_t va = is_u ? (int32_t)((a >> sh) & 0xFFFFu) : (int32_t)(int16_t)((a >> sh) & 0xFFFFu);
                        int32_t vb = is_u ? (int32_t)((b >> sh) & 0xFFFFu) : (int32_t)(int16_t)((b >> sh) & 0xFFFFu);
                        int32_t r = is_sub ? (va - vb) : (va + vb);
                        if (mode == 1u) {
                            int32_t lo = is_u ? 0 : -32768;
                            int32_t hi = is_u ? 65535 : 32767;
                            if (r < lo) r = lo; else if (r > hi) r = hi;
                        } else if (mode == 2u) {
                            r >>= 1;
                        }
                        res |= ((uint32_t)r & 0xFFFFu) << sh;
                    }
                } else {
                    for (unsigned lane = 0u; lane < 4u; ++lane) {
                        uint32_t sh = lane * 8u;
                        int32_t va = is_u ? (int32_t)((a >> sh) & 0xFFu) : (int32_t)(int8_t)((a >> sh) & 0xFFu);
                        int32_t vb = is_u ? (int32_t)((b >> sh) & 0xFFu) : (int32_t)(int8_t)((b >> sh) & 0xFFu);
                        int32_t r = is_sub ? (va - vb) : (va + vb);
                        if (mode == 1u) {
                            int32_t lo = is_u ? 0 : -128;
                            int32_t hi = is_u ? 255 : 127;
                            if (r < lo) r = lo; else if (r > hi) r = hi;
                        } else if (mode == 2u) {
                            r >>= 1;
                        }
                        res |= ((uint32_t)r & 0xFFu) << sh;
                    }
                }
                c->r[rd] = res;
            } else if ((d_op1 & 0xCu) == 0x8u && (d_op2 & 0xCu) == 0x8u) { /* REV / REV16 / RBIT / REVSH / CLZ */
                uint32_t v = c->r[rm];
                if (d_op1 == 0x9u && d_op2 == 0x8u) { /* REV */
                    c->r[rd] = ((v & 0xFFu) << 24u) | ((v & 0xFF00u) << 8u) | ((v >> 8u) & 0xFF00u) | (v >> 24u);
                } else if (d_op1 == 0x9u && d_op2 == 0x9u) { /* REV16 */
                    c->r[rd] = ((v & 0x00FF00FFu) << 8u) | ((v >> 8u) & 0x00FF00FFu);
                } else if (d_op1 == 0x9u && d_op2 == 0xAu) { /* RBIT */
                    uint32_t r = 0u;
                    for (int b = 0; b < 32; ++b) if ((v >> b) & 1u) r |= (1u << (31 - b));
                    c->r[rd] = r;
                } else if (d_op1 == 0x9u && d_op2 == 0xBu) { /* REVSH */
                    uint16_t s16 = (uint16_t)(((v & 0xFFu) << 8u) | ((v >> 8u) & 0xFFu));
                    c->r[rd] = (uint32_t)(int32_t)(int16_t)s16;
                } else if (d_op1 == 0xBu && d_op2 == 0x8u) { /* CLZ */
                    c->r[rd] = clz32(v);
                } else {
                    hardfault(c); return;
                }
            } else {
                hardfault(c); return;
            }
            c->cycles += 1u;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }
        if ((op2 & 0x78u) == 0x30u) { /* Multiply, MLA, MLS, SMMUL, SMMLA, SMLAD, etc. */
            uint32_t m_op1 = (hw1 >> 4u) & 7u;
            uint32_t rn = hw1 & 0xFu;
            uint32_t ra = (hw2 >> 12u) & 0xFu;
            uint32_t rd = (hw2 >> 8u) & 0xFu;
            uint32_t m_op2 = (hw2 >> 4u) & 3u;
            uint32_t rm = hw2 & 0xFu;
            uint64_t cyc = 1u;
            if (m_op1 == 0u && m_op2 == 0u) { /* MUL / MLA */
                uint32_t p = c->r[rn] * c->r[rm];
                c->r[rd] = (ra == 15u) ? p : (p + c->r[ra]);
                cyc = (ra == 15u) ? 1u : 2u;
            } else if (m_op1 == 0u && m_op2 == 1u) { /* MLS */
                c->r[rd] = c->r[ra] - (c->r[rn] * c->r[rm]);
                cyc = 2u;
            } else if (m_op1 == 5u && m_op2 <= 1u) { /* SMMUL / SMMLA */
                int64_t p = (int64_t)(int32_t)c->r[rn] * (int64_t)(int32_t)c->r[rm];
                int64_t acc = (ra == 15u) ? 0 : ((int64_t)(int32_t)c->r[ra] << 32);
                int64_t sum = acc + p + (m_op2 ? (INT64_C(1) << 31) : 0);
                c->r[rd] = (uint32_t)((uint64_t)sum >> 32u);
                cyc = 2u;
            } else if (m_op1 == 1u) { /* SMULBB/BT/TB/TT / SMLABB/BT/TB/TT */
                int32_t a = (m_op2 & 2u) ? (int16_t)(c->r[rn] >> 16u) : (int16_t)(c->r[rn] & 0xFFFFu);
                int32_t b = (m_op2 & 1u) ? (int16_t)(c->r[rm] >> 16u) : (int16_t)(c->r[rm] & 0xFFFFu);
                uint32_t p = (uint32_t)(a * b);
                c->r[rd] = (ra == 15u) ? p : (p + c->r[ra]);
                cyc = (ra == 15u) ? 1u : 2u;
            } else if (m_op1 == 2u && m_op2 <= 1u) { /* SMLAD / SMUAD */
                int32_t a0 = (int16_t)(c->r[rn] & 0xFFFFu), a1 = (int16_t)(c->r[rn] >> 16u);
                uint32_t mv = m_op2 ? ror32(c->r[rm], 16u) : c->r[rm];
                int32_t b0 = (int16_t)(mv & 0xFFFFu), b1 = (int16_t)(mv >> 16u);
                uint32_t p = (uint32_t)(a0 * b0 + a1 * b1);
                c->r[rd] = (ra == 15u) ? p : (p + c->r[ra]);
                cyc = 1u;
            } else if (m_op1 == 3u && m_op2 <= 1u) { /* SMULWB/WT / SMLAWB/WT */
                int64_t a = (int32_t)c->r[rn];
                int64_t b = (m_op2 & 1u) ? (int16_t)(c->r[rm] >> 16u) : (int16_t)(c->r[rm] & 0xFFFFu);
                uint32_t p = (uint32_t)((uint64_t)(a * b) >> 16u);
                c->r[rd] = (ra == 15u) ? p : (p + c->r[ra]);
                cyc = 1u;
            } else {
                hardfault(c); return;
            }
            c->cycles += cyc;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }
        if ((op2 & 0x78u) == 0x38u) { /* Long multiply & Divide (SMULL, UMULL, SMLAL, UMLAL, SDIV, UDIV) */
            uint32_t l_op1 = (hw1 >> 4u) & 7u;
            uint32_t rn    = hw1 & 0xFu;
            uint32_t rdlo  = (hw2 >> 12u) & 0xFu;
            uint32_t rdhi  = (hw2 >> 8u) & 0xFu;
            uint32_t l_op2 = (hw2 >> 4u) & 0xFu;
            uint32_t rm    = hw2 & 0xFu;
            uint64_t cyc   = 1u;
            if (l_op1 == 0u && l_op2 == 0u) { /* SMULL */
                uint64_t p = (uint64_t)((int64_t)(int32_t)c->r[rn] * (int64_t)(int32_t)c->r[rm]);
                c->r[rdlo] = (uint32_t)p; c->r[rdhi] = (uint32_t)(p >> 32u);
            } else if (l_op1 == 2u && l_op2 == 0u) { /* UMULL */
                uint64_t p = (uint64_t)c->r[rn] * (uint64_t)c->r[rm];
                c->r[rdlo] = (uint32_t)p; c->r[rdhi] = (uint32_t)(p >> 32u);
            } else if (l_op1 == 4u && l_op2 == 0u) { /* SMLAL */
                int64_t acc = (int64_t)(((uint64_t)c->r[rdhi] << 32u) | (uint64_t)c->r[rdlo]);
                uint64_t p  = (uint64_t)(acc + (int64_t)(int32_t)c->r[rn] * (int64_t)(int32_t)c->r[rm]);
                c->r[rdlo] = (uint32_t)p; c->r[rdhi] = (uint32_t)(p >> 32u);
            } else if (l_op1 == 6u && l_op2 == 0u) { /* UMLAL */
                uint64_t acc = ((uint64_t)c->r[rdhi] << 32u) | (uint64_t)c->r[rdlo];
                uint64_t p   = acc + (uint64_t)c->r[rn] * (uint64_t)c->r[rm];
                c->r[rdlo] = (uint32_t)p; c->r[rdhi] = (uint32_t)(p >> 32u);
            } else if (l_op1 == 6u && l_op2 == 6u) { /* UMAAL */
                uint64_t p = (uint64_t)c->r[rn] * (uint64_t)c->r[rm] +
                             (uint64_t)c->r[rdlo] + (uint64_t)c->r[rdhi];
                c->r[rdlo] = (uint32_t)p; c->r[rdhi] = (uint32_t)(p >> 32u);
            } else if (l_op1 == 1u && l_op2 == 0xFu) { /* SDIV */
                int32_t a = (int32_t)c->r[rn], b = (int32_t)c->r[rm];
                uint32_t ua = (a < 0) ? (uint32_t)(0u - (uint32_t)a) : (uint32_t)a;
                uint32_t ub = (b < 0) ? (uint32_t)(0u - (uint32_t)b) : (uint32_t)b;
                cyc = div_cycles(ua, ub);
                if (b == 0) c->r[rdhi] = 0u;
                else if (a == INT32_MIN && b == -1) c->r[rdhi] = 0x80000000u;
                else c->r[rdhi] = (uint32_t)(a / b);
            } else if (l_op1 == 3u && l_op2 == 0xFu) { /* UDIV */
                uint32_t a = c->r[rn], b = c->r[rm];
                cyc = div_cycles(a, b);
                c->r[rdhi] = (b == 0u) ? 0u : (a / b);
            } else {
                hardfault(c); return;
            }
            c->cycles += cyc;
            c->prev_lsu = false;
            c->r[15] = next_pc;
            return;
        }
    }

    hardfault(c);
}

/* =========================================================================
 * 16-bit Thumb Execution
 * ========================================================================= */

static void exec_thumb16(Cm4State *c, uint16_t ins, uint32_t pc, bool in_it) {
    uint32_t next_pc = pc + 2u;
    bool setflags = !in_it;
    uint32_t top5 = (ins >> 11u) & 0x1Fu;

    switch (top5) {
        case 0x00u: case 0x01u: case 0x02u: { /* LSL / LSR / ASR imm5 */
            uint32_t imm5 = (ins >> 6u) & 0x1Fu;
            uint32_t rm = (ins >> 3u) & 7u, rd = ins & 7u;
            bool cout = flag_c(c);
            uint32_t res = decode_imm_shift(top5, imm5, c->r[rm], flag_c(c), &cout);
            c->r[rd] = res;
            if (setflags) { set_nz(c, res); if (!(top5 == 0u && imm5 == 0u)) set_c(c, cout); }
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x03u: { /* ADD/SUB reg/imm3 */
            uint32_t opc = (ins >> 9u) & 3u;
            uint32_t rm_i = (ins >> 6u) & 7u, rn = (ins >> 3u) & 7u, rd = ins & 7u;
            uint32_t rhs = (opc & 2u) ? rm_i : c->r[rm_i];
            bool cout = false, vout = false;
            uint32_t res = (opc & 1u) ? add_with_carry(c->r[rn], ~rhs, true, &cout, &vout)
                                      : add_with_carry(c->r[rn], rhs, false, &cout, &vout);
            c->r[rd] = res;
            if (setflags) { set_nz(c, res); set_c(c, cout); set_v(c, vout); }
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x04u: { /* MOVS Rd, #imm8 */
            uint32_t rd = (ins >> 8u) & 7u, imm8 = ins & 0xFFu;
            c->r[rd] = imm8;
            if (setflags) set_nz(c, imm8);
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x05u: { /* CMP Rn, #imm8 */
            uint32_t rn = (ins >> 8u) & 7u, imm8 = ins & 0xFFu;
            bool cout = false, vout = false;
            uint32_t res = add_with_carry(c->r[rn], ~imm8, true, &cout, &vout);
            set_nz(c, res); set_c(c, cout); set_v(c, vout);
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x06u: case 0x07u: { /* ADDS / SUBS Rdn, #imm8 */
            uint32_t rd = (ins >> 8u) & 7u, imm8 = ins & 0xFFu;
            bool cout = false, vout = false;
            uint32_t res = (top5 == 0x06u) ? add_with_carry(c->r[rd], imm8, false, &cout, &vout)
                                           : add_with_carry(c->r[rd], ~imm8, true, &cout, &vout);
            c->r[rd] = res;
            if (setflags) { set_nz(c, res); set_c(c, cout); set_v(c, vout); }
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x08u: {
            if ((ins & 0x0400u) == 0u) { /* Data-processing low regs */
                uint32_t op = (ins >> 6u) & 0xFu;
                uint32_t rm = (ins >> 3u) & 7u, rd = ins & 7u;
                uint32_t a = c->r[rd], b = c->r[rm], res = 0u;
                bool cout = flag_c(c), vout = flag_v(c), set_cv = false, wr = true;
                switch (op) {
                    case 0u:  res = a & b; break;
                    case 1u:  res = a ^ b; break;
                    case 2u:  res = shift_c(a, 0u, b & 0xFFu, flag_c(c), &cout); break;
                    case 3u:  res = shift_c(a, 1u, b & 0xFFu, flag_c(c), &cout); break;
                    case 4u:  res = shift_c(a, 2u, b & 0xFFu, flag_c(c), &cout); break;
                    case 5u:  res = add_with_carry(a, b, flag_c(c), &cout, &vout); set_cv = true; break;
                    case 6u:  res = add_with_carry(a, ~b, flag_c(c), &cout, &vout); set_cv = true; break;
                    case 7u:  res = shift_c(a, 3u, b & 0xFFu, flag_c(c), &cout); break;
                    case 8u:  res = a & b; wr = false; break; /* TST */
                    case 9u:  res = add_with_carry(~b, 0u, true, &cout, &vout); set_cv = true; break; /* RSB #0 */
                    case 10u: res = add_with_carry(a, ~b, true, &cout, &vout); set_cv = true; wr = false; break; /* CMP */
                    case 11u: res = add_with_carry(a, b, false, &cout, &vout); set_cv = true; wr = false; break; /* CMN */
                    case 12u: res = a | b; break;
                    case 13u: res = a * b; break;
                    case 14u: res = a & ~b; break;
                    default:  res = ~b; break;
                }
                if (wr) c->r[rd] = res;
                if (setflags || !wr) {
                    set_nz(c, res);
                    if (op == 2u || op == 3u || op == 4u || op == 7u || set_cv) set_c(c, cout);
                    if (set_cv) set_v(c, vout);
                }
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            /* Special data / branch & exchange */
            uint32_t op = (ins >> 8u) & 3u;
            uint32_t rm = (ins >> 3u) & 0xFu;
            uint32_t rd = (((ins >> 7u) & 1u) << 3u) | (ins & 7u);
            uint32_t rmv = (rm == 15u) ? (pc + 4u) : c->r[rm];
            if (op == 0u) { /* ADD high */
                uint32_t rdv = (rd == 15u) ? (pc + 4u) : c->r[rd];
                write_reg_or_branch(c, rd, rdv + rmv, next_pc);
                if (rd != 15u) { c->cycles += 1u; c->prev_lsu = false; }
                return;
            }
            if (op == 1u) { /* CMP high */
                bool cout = false, vout = false;
                uint32_t res = add_with_carry(c->r[rd], ~rmv, true, &cout, &vout);
                set_nz(c, res); set_c(c, cout); set_v(c, vout);
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            if (op == 2u) { /* MOV high */
                write_reg_or_branch(c, rd, rmv, next_pc);
                if (rd != 15u) { c->cycles += 1u; c->prev_lsu = false; }
                return;
            }
            /* BX / BLX Rm */
            if ((ins >> 7u) & 1u) c->r[14] = next_pc | 1u;
            c->r[15] = rmv & ~1u;
            c->cycles += 3u; c->prev_lsu = false; return;
        }
        case 0x09u: { /* LDR Rt, [PC, #imm8*4] */
            uint32_t rt = (ins >> 8u) & 7u;
            uint32_t addr = ((pc + 4u) & ~3u) + ((ins & 0xFFu) << 2u);
            if (!mem_rd32(c, addr, &c->r[rt])) { hardfault(c); return; }
            c->cycles += lsu_cyc(c, 2u); c->r[15] = next_pc; return;
        }
        case 0x0Au: case 0x0Bu: { /* Load/store register offset */
            uint32_t op = (ins >> 9u) & 7u;
            uint32_t rm = (ins >> 6u) & 7u, rn = (ins >> 3u) & 7u, rt = ins & 7u;
            uint32_t addr = c->r[rn] + c->r[rm];
            bool ok = true;
            if (op == 0u)      ok = mem_wr32(c, addr, c->r[rt]);
            else if (op == 1u) ok = mem_wr16(c, addr, (uint16_t)c->r[rt]);
            else if (op == 2u) ok = mem_wr8(c, addr, (uint8_t)c->r[rt]);
            else if (op == 3u) { uint8_t b = 0u; ok = mem_rd8(c, addr, &b); c->r[rt] = (uint32_t)(int32_t)(int8_t)b; }
            else if (op == 4u) ok = mem_rd32(c, addr, &c->r[rt]);
            else if (op == 5u) { uint16_t h = 0u; ok = mem_rd16(c, addr, &h); c->r[rt] = h; }
            else if (op == 6u) { uint8_t b = 0u; ok = mem_rd8(c, addr, &b); c->r[rt] = b; }
            else               { uint16_t h = 0u; ok = mem_rd16(c, addr, &h); c->r[rt] = (uint32_t)(int32_t)(int16_t)h; }
            if (!ok) { hardfault(c); return; }
            c->cycles += lsu_cyc(c, 2u); c->r[15] = next_pc; return;
        }
        case 0x0Cu: case 0x0Du: case 0x0Eu: case 0x0Fu:
        case 0x10u: case 0x11u: { /* STR/LDR/STRB/LDRB/STRH/LDRH imm5 */
            uint32_t imm5 = (ins >> 6u) & 0x1Fu, rn = (ins >> 3u) & 7u, rt = ins & 7u;
            bool ok = true;
            if (top5 == 0x0Cu)      ok = mem_wr32(c, c->r[rn] + (imm5 << 2u), c->r[rt]);
            else if (top5 == 0x0Du) ok = mem_rd32(c, c->r[rn] + (imm5 << 2u), &c->r[rt]);
            else if (top5 == 0x0Eu) ok = mem_wr8(c, c->r[rn] + imm5, (uint8_t)c->r[rt]);
            else if (top5 == 0x0Fu) { uint8_t b = 0u; ok = mem_rd8(c, c->r[rn] + imm5, &b); c->r[rt] = b; }
            else if (top5 == 0x10u) ok = mem_wr16(c, c->r[rn] + (imm5 << 1u), (uint16_t)c->r[rt]);
            else                    { uint16_t h = 0u; ok = mem_rd16(c, c->r[rn] + (imm5 << 1u), &h); c->r[rt] = h; }
            if (!ok) { hardfault(c); return; }
            c->cycles += lsu_cyc(c, 2u); c->r[15] = next_pc; return;
        }
        case 0x12u: case 0x13u: { /* STR/LDR Rt, [SP, #imm8*4] */
            uint32_t rt = (ins >> 8u) & 7u, addr = c->r[13] + ((ins & 0xFFu) << 2u);
            bool ok = (top5 == 0x12u) ? mem_wr32(c, addr, c->r[rt]) : mem_rd32(c, addr, &c->r[rt]);
            if (!ok) { hardfault(c); return; }
            c->cycles += lsu_cyc(c, 2u); c->r[15] = next_pc; return;
        }
        case 0x14u: case 0x15u: { /* ADR / ADD Rd, SP, #imm8*4 */
            uint32_t rd = (ins >> 8u) & 7u, off = (ins & 0xFFu) << 2u;
            c->r[rd] = ((top5 == 0x14u) ? ((pc + 4u) & ~3u) : c->r[13]) + off;
            c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
        }
        case 0x16u: case 0x17u: { /* Miscellaneous 16-bit */
            uint32_t sub = (ins >> 8u) & 0xFu;
            if (sub == 0u) { /* ADD/SUB SP, #imm7*4 */
                uint32_t off = (ins & 0x7Fu) << 2u;
                c->r[13] = ((ins >> 7u) & 1u) ? (c->r[13] - off) : (c->r[13] + off);
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            if ((sub & 0x5u) == 0x1u) { /* CBZ / CBNZ */
                uint32_t rn = ins & 7u;
                bool nz = ((ins >> 11u) & 1u) != 0u;
                bool take = nz ? (c->r[rn] != 0u) : (c->r[rn] == 0u);
                if (take) {
                    uint32_t imm = (((ins >> 9u) & 1u) << 6u) | (((ins >> 3u) & 0x1Fu) << 1u);
                    c->r[15] = (pc + 4u) + imm;
                    c->cycles += 3u;
                } else {
                    c->r[15] = next_pc;
                    c->cycles += 1u;
                }
                c->prev_lsu = false; return;
            }
            if (sub == 2u) { /* SXTH / SXTB / UXTH / UXTB */
                uint32_t op = (ins >> 6u) & 3u, rm = (ins >> 3u) & 7u, rd = ins & 7u;
                uint32_t v = c->r[rm];
                if (op == 0u)      c->r[rd] = (uint32_t)(int32_t)(int16_t)(v & 0xFFFFu);
                else if (op == 1u) c->r[rd] = (uint32_t)(int32_t)(int8_t)(v & 0xFFu);
                else if (op == 2u) c->r[rd] = v & 0xFFFFu;
                else               c->r[rd] = v & 0xFFu;
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            if (sub == 4u || sub == 5u) { /* PUSH */
                uint32_t mask = (ins & 0xFFu) | (((ins >> 8u) & 1u) << 14u);
                uint32_t n = popcnt32(mask);
                uint32_t addr = c->r[13] - n * 4u;
                c->r[13] = addr;
                for (uint32_t r = 0u; r < 16u; ++r) {
                    if ((mask >> r) & 1u) {
                        if (!mem_wr32(c, addr, c->r[r])) { hardfault(c); return; }
                        addr += 4u;
                    }
                }
                c->cycles += 1u + n; c->prev_lsu = true; c->r[15] = next_pc; return;
            }
            if (sub == 0xCu || sub == 0xDu) { /* POP */
                uint32_t mask = (ins & 0xFFu) | (((ins >> 8u) & 1u) << 15u);
                uint32_t n = popcnt32(mask);
                uint32_t addr = c->r[13];
                bool wrote_pc = false;
                for (uint32_t r = 0u; r < 16u; ++r) {
                    if ((mask >> r) & 1u) {
                        uint32_t v = 0u;
                        if (!mem_rd32(c, addr, &v)) { hardfault(c); return; }
                        if (r == 15u) { c->r[15] = v & ~1u; wrote_pc = true; }
                        else c->r[r] = v;
                        addr += 4u;
                    }
                }
                c->r[13] = addr;
                c->cycles += 1u + n + (wrote_pc ? 2u : 0u);
                c->prev_lsu = !wrote_pc;
                if (!wrote_pc) c->r[15] = next_pc;
                return;
            }
            if (sub == 0xAu) { /* REV / REV16 / REVSH */
                uint32_t op = (ins >> 6u) & 3u, rm = (ins >> 3u) & 7u, rd = ins & 7u;
                uint32_t v = c->r[rm];
                if (op == 0u)      c->r[rd] = ((v & 0xFFu) << 24u) | ((v & 0xFF00u) << 8u) | ((v >> 8u) & 0xFF00u) | (v >> 24u);
                else if (op == 1u) c->r[rd] = ((v & 0x00FF00FFu) << 8u) | ((v >> 8u) & 0x00FF00FFu);
                else if (op == 3u) c->r[rd] = (uint32_t)(int32_t)(int16_t)(((v & 0xFFu) << 8u) | ((v >> 8u) & 0xFFu));
                else { hardfault(c); return; }
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            if (sub == 0xEu) { /* BKPT */
                if ((ins & 0xFFu) == 0xABu) { handle_semihosting(c); c->cycles += 1u; c->r[15] = next_pc; return; }
                hardfault(c); return;
            }
            if (sub == 0xFu) { /* IT / NOP / hints */
                if ((ins & 0x0Fu) != 0u) {
                    c->itstate = (uint8_t)(ins & 0xFFu);
                }
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            if (sub == 6u) { /* CPSID / CPSIE */
                c->cycles += 1u; c->prev_lsu = false; c->r[15] = next_pc; return;
            }
            hardfault(c); return;
        }
        case 0x18u: case 0x19u: { /* STMIA / LDMIA */
            uint32_t rn = (ins >> 8u) & 7u, mask = ins & 0xFFu;
            uint32_t n = popcnt32(mask), addr = c->r[rn];
            for (uint32_t r = 0u; r < 8u; ++r) {
                if ((mask >> r) & 1u) {
                    bool ok = (top5 == 0x18u) ? mem_wr32(c, addr, c->r[r]) : mem_rd32(c, addr, &c->r[r]);
                    if (!ok) { hardfault(c); return; }
                    addr += 4u;
                }
            }
            if (top5 == 0x18u || ((mask >> rn) & 1u) == 0u) c->r[rn] = addr;
            c->cycles += 1u + n; c->prev_lsu = true; c->r[15] = next_pc; return;
        }
        case 0x1Au: case 0x1Bu: { /* B<cond> / UDF / SVC */
            uint32_t cond = (ins >> 8u) & 0xFu;
            if (cond == 0xEu || cond == 0xFu) { hardfault(c); return; }
            if (cond_pass(c, cond)) {
                int32_t off = sext32(ins & 0xFFu, 8u) << 1;
                c->r[15] = (pc + 4u) + (uint32_t)off;
                c->cycles += 3u;
            } else {
                c->r[15] = next_pc;
                c->cycles += 1u;
            }
            c->prev_lsu = false; return;
        }
        case 0x1Cu: { /* B imm11 */
            int32_t off = sext32(ins & 0x7FFu, 11u) << 1;
            c->r[15] = (pc + 4u) + (uint32_t)off;
            c->cycles += 3u; c->prev_lsu = false; return;
        }
        default:
            hardfault(c); return;
    }
}

static void cm4_step(Cm4State *c) {
    uint32_t pc = c->r[15];
    uint16_t hw1 = 0u;
    if (!mem_rd16(c, pc, &hw1)) { hardfault(c); return; }
    bool is_32 = ((hw1 >> 11u) >= 0x1Du);
    uint16_t hw2 = 0u;
    if (is_32 && !mem_rd16(c, pc + 2u, &hw2)) { hardfault(c); return; }
    c->insns++;

    bool in_it = ((c->itstate & 0x0Fu) != 0u);
    bool exec  = true;
    if (in_it) {
        uint32_t cond = (uint32_t)(c->itstate >> 4u);
        exec = cond_pass(c, cond);
        /* Advance ITSTATE */
        uint8_t next_mask = (uint8_t)(((unsigned)c->itstate << 1u) & 0x1Fu);
        if ((next_mask & 0x0Fu) == 0u) c->itstate = 0u;
        else c->itstate = (uint8_t)((c->itstate & 0xE0u) | next_mask);
    }

    if (!exec) {
        c->r[15] = pc + (is_32 ? 4u : 2u);
        c->cycles += 1u;
        c->prev_lsu = false;
        return;
    }

    if (is_32) exec_thumb32(c, hw1, hw2, pc);
    else       exec_thumb16(c, hw1, pc, in_it);
}

static uint32_t rd_le32_buf(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static uint16_t rd_le16_buf(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static bool load_elf(Cm4State *c, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cm4_cycle_sim: cannot open %s\n", path); return false; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 52) { fclose(f); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1u, (size_t)fsz, f) != (size_t)fsz) { free(buf); fclose(f); return false; }
    fclose(f);
    if (buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') { free(buf); return false; }

    uint32_t e_phoff = rd_le32_buf(buf + 28);
    uint16_t e_phentsize = rd_le16_buf(buf + 42);
    uint16_t e_phnum = rd_le16_buf(buf + 44);

    for (uint16_t i = 0u; i < e_phnum; ++i) {
        const uint8_t *ph = buf + e_phoff + (size_t)i * (size_t)e_phentsize;
        uint32_t p_type   = rd_le32_buf(ph + 0);
        uint32_t p_offset = rd_le32_buf(ph + 4);
        uint32_t p_vaddr  = rd_le32_buf(ph + 8);
        uint32_t p_paddr  = rd_le32_buf(ph + 12);
        uint32_t p_filesz = rd_le32_buf(ph + 16);
        if (p_type != 1u || p_filesz == 0u) continue;
        /* Load at p_paddr (Flash LMA for .data, Flash for .text) AND at p_vaddr if in RAM */
        uint32_t dst = p_paddr;
        if (dst < CM4_FLASH_SIZE && dst + p_filesz <= CM4_FLASH_SIZE) {
            memcpy(c->flash + dst, buf + p_offset, p_filesz);
        } else if (dst >= CM4_RAM_BASE && dst - CM4_RAM_BASE + p_filesz <= CM4_RAM_SIZE) {
            memcpy(c->ram + (dst - CM4_RAM_BASE), buf + p_offset, p_filesz);
        }
        if (p_vaddr != dst && p_vaddr >= CM4_RAM_BASE &&
            p_vaddr - CM4_RAM_BASE + p_filesz <= CM4_RAM_SIZE) {
            memcpy(c->ram + (p_vaddr - CM4_RAM_BASE), buf + p_offset, p_filesz);
        }
    }
    free(buf);
    return true;
}

int main(int argc, char **argv) {
    bool show_cycles = false;
    uint64_t max_steps = CM4_DEFAULT_MAX_STEPS;
    const char *elf_path = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--cycles") == 0) {
            show_cycles = true;
        } else if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--max-steps=", 12) == 0) {
            max_steps = strtoull(argv[i] + 12, NULL, 0);
        } else if (argv[i][0] != '-') {
            elf_path = argv[i];
        } else {
            fprintf(stderr, "Usage: cm4_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
            return 2;
        }
    }
    if (!elf_path) {
        fprintf(stderr, "Usage: cm4_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
        return 2;
    }

    Cm4State st;
    memset(&st, 0, sizeof(st));
    st.flash = (uint8_t *)calloc(1u, CM4_FLASH_SIZE);
    st.ram   = (uint8_t *)calloc(1u, CM4_RAM_SIZE);
    if (!st.flash || !st.ram) { free(st.flash); free(st.ram); return 1; }

    if (!load_elf(&st, elf_path)) { free(st.flash); free(st.ram); return 1; }

    uint32_t init_sp = 0u, init_pc = 0u;
    if (!mem_rd32(&st, 0u, &init_sp) || !mem_rd32(&st, 4u, &init_pc)) {
        free(st.flash); free(st.ram); return 1;
    }
    st.r[13]   = init_sp & ~3u;
    st.r[14]   = 0xFFFFFFFFu;
    st.r[15]   = init_pc & ~1u;
    st.sp_init = st.r[13];
    st.sp_min  = st.r[13];

    while (!st.halted) {
        if (max_steps > 0u && st.insns >= max_steps) {
            fprintf(stderr, "cm4_cycle_sim: exceeded --max-steps %" PRIu64 " at PC=0x%08" PRIx32 "\n",
                    max_steps, st.r[15]);
            st.exit_code = 124;
            break;
        }
        cm4_step(&st);
        if (st.r[13] < st.sp_min && st.r[13] >= CM4_RAM_BASE) st.sp_min = st.r[13];
    }

    fflush(stdout);
    if (show_cycles) {
        double cpi = (st.insns > 0u) ? ((double)st.cycles / (double)st.insns) : 0.0;
        uint32_t sp_peak = (st.sp_init >= st.sp_min) ? (st.sp_init - st.sp_min) : 0u;
        fprintf(stderr, "CYCLES=%" PRIu64 " INSNS=%" PRIu64 " CPI=%.2f STACK_PEAK=%" PRIu32 "\n",
                st.cycles, st.insns, cpi, sp_peak);
    }
    free(st.flash);
    free(st.ram);
    return st.exit_code & 0xFF;
}

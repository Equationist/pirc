/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Intel 8051 / MCS-51 (i8051-unknown-elf) Assembly Emitter.
 *
 * Emits standard Intel/AS31 MCS-51 assembly syntax with:
 *   - r0..r3  = Bank 0 R0:R1..R6:R7 (IRAM 0x00..0x07, caller-saved args/rets)
 *   - r4..r9  = IRAM 0x20..0x2B (callee-saved, bit-addressable)
 *   - r10     = IRAM 0x2C..0x2D (caller-saved, bit-addressable)
 *   - r11     = IRAM 0x2E..0x2F (SCRATCH_GP0, caller-saved, bit-addressable)
 *   - r12     = IRAM 0x08..0x09 (SCRATCH_GP1, caller-saved)
 *   - r13     = IRAM 0x0A..0x0B (SCRATCH_GP2, callee-saved)
 *   - SPX     = IRAM 0x0C..0x0D (16-bit XDATA stack pointer)
 *   - FPX     = IRAM 0x0E..0x0F (16-bit XDATA frame pointer)
 *   - T0..T7  = IRAM 0x10..0x17 (emitter internal byte temporaries)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* Emitter internal scratch IRAM byte addresses (0x10..0x17) */
#define I8051_T0 0x10u
#define I8051_T1 0x11u
#define I8051_T2 0x12u
#define I8051_T3 0x13u
#define I8051_T4 0x14u
#define I8051_T5 0x15u
#define I8051_T6 0x16u
#define I8051_T7 0x17u

typedef enum {
    DPTR_UNKNOWN = 0,
    DPTR_REG_DISP,
    DPTR_SYM_OFF
} I8051DptrKind;

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    const uint32_t *blk_off;
    uint32_t        cur_blk;
    uint32_t        local_seq;
    /* Per-basic-block DPTR / constant / symbol-address tracking */
    I8051DptrKind   dptr_kind;
    MPReg           dptr_base;
    int16_t         dptr_disp;
    const char     *dptr_sym;
    int64_t         dptr_sym_off;
    bool            reg_imm_ok[16];
    uint16_t        reg_imm[16];
    bool            reg_sym_ok[16];
    const char     *reg_sym[16];
    int64_t         reg_sym_off[16];
} I8051AsmCtx;

static void state_reset_all(I8051AsmCtx *ctx) {
    ctx->dptr_kind = DPTR_UNKNOWN;
    for (uint32_t i = 0u; i < 16u; ++i) {
        ctx->reg_imm_ok[i] = false;
        ctx->reg_sym_ok[i] = false;
    }
}

static void state_kill_reg(I8051AsmCtx *ctx, MPReg r) {
    uint32_t idx = (uint32_t)r & 15u;
    ctx->reg_imm_ok[idx] = false;
    ctx->reg_sym_ok[idx] = false;
    if (ctx->dptr_kind == DPTR_REG_DISP && ((uint32_t)ctx->dptr_base & 15u) == idx) {
        ctx->dptr_kind = DPTR_UNKNOWN;
    }
}

static bool i8051_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "a", "b", "c", "ab", "acc", "psw", "sp", "dpl", "dph", "dptr", "ie", "ea",
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "ar0", "ar1", "ar2", "ar3", "ar4", "ar5", "ar6", "ar7"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

/* Direct IRAM byte address for 16-bit register pair r (is_hi: 0=lo, 1=hi). */
static uint8_t reg_iram_addr(MPReg r, bool is_hi) {
    static const uint8_t LO_ADDR[16] = {
        0x00u, /* r0  = R0:R1 */
        0x02u, /* r1  = R2:R3 */
        0x04u, /* r2  = R4:R5 */
        0x06u, /* r3  = R6:R7 */
        0x20u, /* r4  */
        0x22u, /* r5  */
        0x24u, /* r6  */
        0x26u, /* r7  */
        0x28u, /* r8  */
        0x2Au, /* r9  */
        0x2Cu, /* r10 */
        0x2Eu, /* r11 (SCRATCH_GP0) */
        0x08u, /* r12 (SCRATCH_GP1) */
        0x0Au, /* r13 (SCRATCH_GP2) */
        0x0Cu, /* r14 (SPX) */
        0x0Eu  /* r15 (FPX) */
    };
    return (uint8_t)(LO_ADDR[(uint32_t)r & 15u] + (is_hi ? 1u : 0u));
}

static bool reg_is_bank0(MPReg r) {
    return ((uint32_t)r & 15u) <= 3u;
}

/* Best operand name for instructions accepting Rn OR direct (ADD/SUBB/ANL/ORL/XRL/MOV A,op/INC/DEC). */
static const char *reg_op(MPReg r, bool is_hi) {
    static const char *const LO_OP[16] = {
        "R0", "R2", "R4", "R6",
        "0x20", "0x22", "0x24", "0x26", "0x28", "0x2A", "0x2C", "0x2E",
        "0x08", "0x0A", "0x0C", "0x0E"
    };
    static const char *const HI_OP[16] = {
        "R1", "R3", "R5", "R7",
        "0x21", "0x23", "0x25", "0x27", "0x29", "0x2B", "0x2D", "0x2F",
        "0x09", "0x0B", "0x0D", "0x0F"
    };
    uint32_t idx = (uint32_t)r & 15u;
    return is_hi ? HI_OP[idx] : LO_OP[idx];
}

/* Always returns direct IRAM hex address (required for PUSH/POP, MOV direct,direct, ANL direct,A). */
static const char *reg_dir(MPReg r, bool is_hi) {
    static const char *const LO_DIR[16] = {
        "0x00", "0x02", "0x04", "0x06",
        "0x20", "0x22", "0x24", "0x26", "0x28", "0x2A", "0x2C", "0x2E",
        "0x08", "0x0A", "0x0C", "0x0E"
    };
    static const char *const HI_DIR[16] = {
        "0x01", "0x03", "0x05", "0x07",
        "0x21", "0x23", "0x25", "0x27", "0x29", "0x2B", "0x2D", "0x2F",
        "0x09", "0x0B", "0x0D", "0x0F"
    };
    uint32_t idx = (uint32_t)r & 15u;
    return is_hi ? HI_DIR[idx] : LO_DIR[idx];
}

/* Copy one byte dst_byte = src_byte without clobbering A (2 MC always). */
static void emit_mov_byte(FILE *out, MPReg d, bool d_hi, MPReg s, bool s_hi) {
    if (d == s && d_hi == s_hi) return;
    if (reg_is_bank0(d)) {
        /* MOV Rn, direct (2B, 2 MC) */
        fprintf(out, "\tMOV %s, %s\n", reg_op(d, d_hi), reg_dir(s, s_hi));
    } else if (reg_is_bank0(s)) {
        /* MOV direct, Rn (2B, 2 MC) */
        fprintf(out, "\tMOV %s, %s\n", reg_dir(d, d_hi), reg_op(s, s_hi));
    } else {
        /* MOV direct, direct (3B, 2 MC) */
        fprintf(out, "\tMOV %s, %s\n", reg_dir(d, d_hi), reg_dir(s, s_hi));
    }
}

/* Load DPTR = base + disp, reusing live DPTR (0 MC / INC DPTR = 2 MC) and
 * known symbol-address registers (MOV DPTR, #sym+off = 2 MC) within a block! */
static void emit_load_dptr(I8051AsmCtx *ctx, MPReg base, int16_t disp) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    uint32_t bidx = (uint32_t)base & 15u;

    /* Fast path 1: base holds a known symbol+off -> MOV DPTR, #sym+(off+disp) (2 MC, 3B)
     * or reuse/INC DPTR if already pointing at the same symbol! */
    if (ctx->reg_sym_ok[bidx]) {
        const char *sname = ctx->reg_sym[bidx];
        int64_t soff = ctx->reg_sym_off[bidx] + (int64_t)disp;
        if (ctx->dptr_kind == DPTR_SYM_OFF && ctx->dptr_sym == sname) {
            int64_t delta = soff - ctx->dptr_sym_off;
            if (delta == 0) return;
            if (delta == 1) {
                fprintf(out, "\tINC DPTR\n");
                ctx->dptr_sym_off = soff;
                return;
            }
        }
        fputs("\tMOV DPTR, #", out);
        pir_asm_emit_sym(out, target, sname, NULL, i8051_needs_sym_quote);
        if (soff > 0) fprintf(out, "+%" PRId64, soff);
        else if (soff < 0) fprintf(out, "%" PRId64, soff);
        fputc('\n', out);
        ctx->dptr_kind    = DPTR_SYM_OFF;
        ctx->dptr_sym     = sname;
        ctx->dptr_sym_off = soff;
        return;
    }

    /* Fast path 2: DPTR already holds base + prev_disp within [0..3] bytes! */
    if (ctx->dptr_kind == DPTR_REG_DISP && ((uint32_t)ctx->dptr_base & 15u) == bidx) {
        uint16_t diff = (uint16_t)((uint16_t)disp - (uint16_t)ctx->dptr_disp);
        if (diff == 0u) return;
        /* For disp == 0 reload costs 4 MC (4-6B); for disp != 0 reload costs 6 MC (12B).
         * 1x INC DPTR = 2 MC (1B), 2x INC DPTR = 4 MC (2B), 3x INC DPTR = 6 MC (3B). */
        uint16_t max_inc = (disp == 0) ? 1u : 3u;
        if (diff <= max_inc) {
            for (uint16_t k = 0u; k < diff; ++k) fprintf(out, "\tINC DPTR\n");
            ctx->dptr_disp = disp;
            return;
        }
    }

    uint16_t udisp = (uint16_t)disp;
    uint8_t dlo = (uint8_t)(udisp & 0xFFu);
    uint8_t dhi = (uint8_t)((udisp >> 8u) & 0xFFu);
    if (udisp == 0u) {
        fprintf(out, "\tMOV DPL, %s\n", reg_op(base, false));
        fprintf(out, "\tMOV DPH, %s\n", reg_op(base, true));
    } else if (dlo == 0u) {
        fprintf(out, "\tMOV DPL, %s\n", reg_op(base, false));
        fprintf(out, "\tMOV A, %s\n", reg_op(base, true));
        fprintf(out, "\tADD A, #0x%02X\n", (unsigned)dhi);
        fprintf(out, "\tMOV DPH, A\n");
    } else {
        fprintf(out, "\tMOV A, %s\n", reg_op(base, false));
        fprintf(out, "\tADD A, #0x%02X\n", (unsigned)dlo);
        fprintf(out, "\tMOV DPL, A\n");
        fprintf(out, "\tMOV A, %s\n", reg_op(base, true));
        fprintf(out, "\tADDC A, #0x%02X\n", (unsigned)dhi);
        fprintf(out, "\tMOV DPH, A\n");
    }
    ctx->dptr_kind = DPTR_REG_DISP;
    ctx->dptr_base = base;
    ctx->dptr_disp = disp;
}

static void dptr_advance_1(I8051AsmCtx *ctx) {
    if (ctx->dptr_kind == DPTR_REG_DISP) {
        ctx->dptr_disp = (int16_t)((uint16_t)ctx->dptr_disp + 1u);
    } else if (ctx->dptr_kind == DPTR_SYM_OFF) {
        ctx->dptr_sym_off += 1;
    }
}

static uint32_t redir_blk(const I8051AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static bool i8051_can_short_jump(const I8051AsmCtx *ctx, uint32_t tgt_blk) {
    if (!ctx->blk_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_off[tgt_blk] - ctx->blk_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_off[ctx->cur_blk + 1u] - ctx->blk_off[tgt_blk];
    }
    return dist <= 116u;
}

static void emit_jmp_blk(FILE *out, const I8051AsmCtx *ctx, const char *lp,
                         uint32_t fn_idx, uint32_t tgt_blk) {
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        fprintf(out, "\tSJMP %sF%u_B%u\n", lp, fn_idx, tgt_blk);
    } else {
        fprintf(out, "\tLJMP %sF%u_B%u\n", lp, fn_idx, tgt_blk);
    }
}

/* Emit conditional branch to block target using true_j / inv_j (e.g. "JZ"/"JNZ", "JC"/"JNC"). */
static void emit_cond_blk(FILE *out, I8051AsmCtx *ctx, const char *true_j, const char *inv_j,
                          const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        fprintf(out, "\t%s %sF%u_B%u\n", true_j, lp, fn_idx, tgt_blk);
    } else {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %sj_%u\n", inv_j, lp, seq);
        fprintf(out, "\tLJMP %sF%u_B%u\n", lp, fn_idx, tgt_blk);
        fprintf(out, "%sj_%u:\n", lp, seq);
    }
}

/* Emit JB/JNB bit_addr to block target. */
static void emit_bit_cond_blk(FILE *out, I8051AsmCtx *ctx, bool jump_if_set, uint8_t bit_addr,
                              const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    const char *tj = jump_if_set ? "JB" : "JNB";
    const char *ij = jump_if_set ? "JNB" : "JB";
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        fprintf(out, "\t%s 0x%02X, %sF%u_B%u\n", tj, (unsigned)bit_addr, lp, fn_idx, tgt_blk);
    } else {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s 0x%02X, %sj_%u\n", ij, (unsigned)bit_addr, lp, seq);
        fprintf(out, "\tLJMP %sF%u_B%u\n", lp, fn_idx, tgt_blk);
        fprintf(out, "%sj_%u:\n", lp, seq);
    }
}

typedef enum {
    I8051_CMP_NORMAL = 0,
    I8051_CMP_ALWAYS_TRUE,
    I8051_CMP_ALWAYS_FALSE
} I8051CmpKind;

/* Normalize immediate comparison lhs <cc> imm into {EQ, NE, LT, GE, CC, CS}. */
static I8051CmpKind i8051_norm_cmp_imm(MCond cc, uint8_t w, uint16_t raw_imm,
                                       MCond *out_cc, uint16_t *out_imm) {
    uint16_t imm = (w == 1u) ? (raw_imm & 0xFFu) : raw_imm;
    uint16_t smax = (w == 1u) ? 0x007Fu : 0x7FFFu;
    uint16_t smin = (w == 1u) ? 0x0080u : 0x8000u;
    uint16_t umax = (w == 1u) ? 0x00FFu : 0xFFFFu;
    *out_cc  = cc;
    *out_imm = imm;
    switch (cc) {
        case MCOND_EQ:
        case MCOND_NE:
            return I8051_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return I8051_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return I8051_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return I8051_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc = MCOND_NE;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return I8051_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc = MCOND_EQ;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return I8051_CMP_NORMAL;
    }
    return I8051_CMP_NORMAL;
}

static MCond i8051_swap_cond_asm(MCond cc) {
    switch (cc) {
        case MCOND_GT: return MCOND_LT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_HI: return MCOND_CC;
        case MCOND_LS: return MCOND_CS;
        case MCOND_LT: return MCOND_GT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_CS: return MCOND_LS;
        case MCOND_EQ: case MCOND_NE:
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return cc;
    }
    return cc;
}

/* Emit compare-and-branch for lhs <cc> rhs_op (width 1 or 2). */
static void emit_cmp_br(FILE *out, I8051AsmCtx *ctx, uint8_t w, MPReg lhs,
                        const MOperand *rhs_op, MCond cc,
                        const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    bool is_imm = (rhs_op->kind == MOP_IMM);
    uint16_t imm = 0u;
    MPReg rhs = I8051_R0;

    if (is_imm) {
        I8051CmpKind ck = i8051_norm_cmp_imm(cc, w, (uint16_t)(rhs_op->u.imm & 0xFFFF), &cc, &imm);
        if (ck == I8051_CMP_ALWAYS_FALSE) return;
        if (ck == I8051_CMP_ALWAYS_TRUE) {
            emit_jmp_blk(out, ctx, lp, fn_idx, tgt_blk);
            return;
        }
    } else {
        rhs = rhs_op->u.preg;
        if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
            MPReg t = lhs; lhs = rhs; rhs = t;
            cc = i8051_swap_cond_asm(cc);
        }
    }

    uint8_t ilo = (uint8_t)(imm & 0xFFu);
    uint8_t ihi = (uint8_t)((imm >> 8u) & 0xFFu);

    /* Fast path: signed < 0 / >= 0 via sign bit (bit 7 of hi or lo byte)! */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        bool sign_hi = (w == 2u);
        uint8_t addr = reg_iram_addr(lhs, sign_hi);
        if (addr >= 0x20u && addr <= 0x2Fu) {
            uint8_t bit = (uint8_t)(((addr - 0x20u) << 3u) | 7u);
            emit_bit_cond_blk(out, ctx, (cc == MCOND_LT), bit, lp, fn_idx, tgt_blk);
        } else {
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, sign_hi));
            emit_bit_cond_blk(out, ctx, (cc == MCOND_LT), 0xE7u, lp, fn_idx, tgt_blk);
        }
        return;
    }

    /* EQ / NE */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (is_imm && imm == 0u) {
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
            if (w == 2u) fprintf(out, "\tORL A, %s\n", reg_op(lhs, true));
            emit_cond_blk(out, ctx,
                          (cc == MCOND_EQ) ? "JZ" : "JNZ",
                          (cc == MCOND_EQ) ? "JNZ" : "JZ",
                          lp, fn_idx, tgt_blk);
            return;
        }
        if (w == 1u) {
            if (is_imm && cc == MCOND_NE && i8051_can_short_jump(ctx, tgt_blk)) {
                if (reg_is_bank0(lhs)) {
                    fprintf(out, "\tCJNE %s, #0x%02X, %sF%u_B%u\n",
                            reg_op(lhs, false), (unsigned)ilo, lp, fn_idx, tgt_blk);
                } else {
                    fprintf(out, "\tMOV A, %s\n\tCJNE A, #0x%02X, %sF%u_B%u\n",
                            reg_op(lhs, false), (unsigned)ilo, lp, fn_idx, tgt_blk);
                }
                return;
            }
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
            if (is_imm) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ilo);
            else        fprintf(out, "\tXRL A, %s\n", reg_op(rhs, false));
            emit_cond_blk(out, ctx,
                          (cc == MCOND_EQ) ? "JZ" : "JNZ",
                          (cc == MCOND_EQ) ? "JNZ" : "JZ",
                          lp, fn_idx, tgt_blk);
            return;
        }
        /* w == 2 EQ / NE */
        if (cc == MCOND_NE) {
            if (is_imm && reg_is_bank0(lhs) && i8051_can_short_jump(ctx, tgt_blk)) {
                fprintf(out, "\tCJNE %s, #0x%02X, %sF%u_B%u\n",
                        reg_op(lhs, false), (unsigned)ilo, lp, fn_idx, tgt_blk);
                fprintf(out, "\tCJNE %s, #0x%02X, %sF%u_B%u\n",
                        reg_op(lhs, true), (unsigned)ihi, lp, fn_idx, tgt_blk);
                return;
            }
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
            if (is_imm) {
                if (ilo != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ilo);
            } else {
                fprintf(out, "\tXRL A, %s\n", reg_op(rhs, false));
            }
            emit_cond_blk(out, ctx, "JNZ", "JZ", lp, fn_idx, tgt_blk);
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
            if (is_imm) {
                if (ihi != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ihi);
            } else {
                fprintf(out, "\tXRL A, %s\n", reg_op(rhs, true));
            }
            emit_cond_blk(out, ctx, "JNZ", "JZ", lp, fn_idx, tgt_blk);
        } else {
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
            if (is_imm) {
                if (ilo != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ilo);
            } else {
                fprintf(out, "\tXRL A, %s\n", reg_op(rhs, false));
            }
            fprintf(out, "\tJNZ %scne_%u\n", lp, seq);
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
            if (is_imm) {
                if (ihi != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ihi);
            } else {
                fprintf(out, "\tXRL A, %s\n", reg_op(rhs, true));
            }
            emit_cond_blk(out, ctx, "JZ", "JNZ", lp, fn_idx, tgt_blk);
            fprintf(out, "%scne_%u:\n", lp, seq);
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u) and Signed LT (<s) / GE (>=s): compute lhs - rhs via SUBB. */
    fprintf(out, "\tCLR C\n");
    fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
    if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ilo);
    else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, false));
    if (w == 2u) {
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
        if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ihi);
        else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, true));
    }

    if (cc == MCOND_CC || cc == MCOND_CS) {
        emit_cond_blk(out, ctx,
                      (cc == MCOND_CC) ? "JC" : "JNC",
                      (cc == MCOND_CC) ? "JNC" : "JC",
                      lp, fn_idx, tgt_blk);
        return;
    }

    /* Signed LT / GE: (ACC.7 ^ PSW.2) == 1 iff LT. */
    uint32_t seq = ctx->local_seq++;
    fprintf(out, "\tJNB 0xD2, %snov_%u\n", lp, seq);
    fprintf(out, "\tCPL 0xE7\n");
    fprintf(out, "%snov_%u:\n", lp, seq);
    emit_bit_cond_blk(out, ctx, (cc == MCOND_LT), 0xE7u, lp, fn_idx, tgt_blk);
}

/* Emit dst = (lhs <cc> rhs_op) ? 1 : 0 (sets full 16-bit pair: lo=0/1, hi=0). */
static void emit_cmp_set(FILE *out, I8051AsmCtx *ctx, uint8_t w, MPReg dst, MPReg lhs,
                         const MOperand *rhs_op, MCond cc, const char *lp) {
    bool is_imm = (rhs_op->kind == MOP_IMM);
    uint16_t imm = 0u;
    MPReg rhs = I8051_R0;

    if (is_imm) {
        I8051CmpKind ck = i8051_norm_cmp_imm(cc, w, (uint16_t)(rhs_op->u.imm & 0xFFFF), &cc, &imm);
        if (ck == I8051_CMP_ALWAYS_FALSE) {
            fprintf(out, "\tMOV %s, #0\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
            return;
        }
        if (ck == I8051_CMP_ALWAYS_TRUE) {
            fprintf(out, "\tMOV %s, #1\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
            return;
        }
    } else {
        rhs = rhs_op->u.preg;
        if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
            MPReg t = lhs; lhs = rhs; rhs = t;
            cc = i8051_swap_cond_asm(cc);
        }
    }

    uint8_t ilo = (uint8_t)(imm & 0xFFu);
    uint8_t ihi = (uint8_t)((imm >> 8u) & 0xFFu);

    /* Branchless unsigned CC (<u) / CS (>=u): CY -> A via RLC A! */
    if (cc == MCOND_CC || cc == MCOND_CS) {
        fprintf(out, "\tCLR C\n");
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
        if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ilo);
        else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, false));
        if (w == 2u) {
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
            if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ihi);
            else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, true));
        }
        if (cc == MCOND_CS) fprintf(out, "\tCPL C\n");
        fprintf(out, "\tCLR A\n\tRLC A\n");
        fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
        return;
    }

    /* Branchless signed < 0 / >= 0: sign bit -> C -> RLC A! */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, w == 2u));
        fprintf(out, "\tRLC A\n");
        if (cc == MCOND_GE) fprintf(out, "\tCPL C\n");
        fprintf(out, "\tCLR A\n\tRLC A\n");
        fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
        return;
    }

    /* Branchless signed LT / GE: SUBB -> N^OV -> C -> RLC A! */
    if (cc == MCOND_LT || cc == MCOND_GE) {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\tCLR C\n");
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
        if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ilo);
        else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, false));
        if (w == 2u) {
            fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
            if (is_imm) fprintf(out, "\tSUBB A, #0x%02X\n", (unsigned)ihi);
            else        fprintf(out, "\tSUBB A, %s\n", reg_op(rhs, true));
        }
        fprintf(out, "\tJNB 0xD2, %snov_%u\n", lp, seq);
        fprintf(out, "\tCPL 0xE7\n");
        fprintf(out, "%snov_%u:\n", lp, seq);
        fprintf(out, "\tRLC A\n");
        if (cc == MCOND_GE) fprintf(out, "\tCPL C\n");
        fprintf(out, "\tCLR A\n\tRLC A\n");
        fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
        return;
    }

    /* EQ / NE: compute diff_or = (lhs_lo ^ rhs_lo) | (lhs_hi ^ rhs_hi), then set 0/1! */
    uint32_t seq = ctx->local_seq++;
    if (is_imm && imm == 0u) {
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
        if (w == 2u) fprintf(out, "\tORL A, %s\n", reg_op(lhs, true));
    } else if (w == 1u) {
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
        if (is_imm) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ilo);
        else        fprintf(out, "\tXRL A, %s\n", reg_op(rhs, false));
    } else {
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, false));
        if (is_imm) { if (ilo != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ilo); }
        else        { fprintf(out, "\tXRL A, %s\n", reg_op(rhs, false)); }
        fprintf(out, "\tMOV B, A\n");
        fprintf(out, "\tMOV A, %s\n", reg_op(lhs, true));
        if (is_imm) { if (ihi != 0u) fprintf(out, "\tXRL A, #0x%02X\n", (unsigned)ihi); }
        else        { fprintf(out, "\tXRL A, %s\n", reg_op(rhs, true)); }
        fprintf(out, "\tORL A, B\n");
    }
    /* Now A == 0 iff equal! */
    if (cc == MCOND_NE) {
        fprintf(out, "\tJZ %scm_%u\n", lp, seq);
        fprintf(out, "\tMOV A, #1\n");
        fprintf(out, "%scm_%u:\n", lp, seq);
        fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(dst, false), reg_op(dst, true));
    } else {
        fprintf(out, "\tMOV %s, #1\n", reg_op(dst, false));
        fprintf(out, "\tJZ %scm_%u\n", lp, seq);
        fprintf(out, "\tMOV %s, #0\n", reg_op(dst, false));
        fprintf(out, "%scm_%u:\n", lp, seq);
        fprintf(out, "\tMOV %s, #0\n", reg_op(dst, true));
    }
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    I8051AsmCtx *ctx = (I8051AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint16_t v = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
            uint32_t didx = (uint32_t)d & 15u;
            if (ctx->reg_imm_ok[didx] && ctx->reg_imm[didx] == v) return;
            uint8_t lo = (uint8_t)(v & 0xFFu);
            uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
            if (!reg_is_bank0(d) && lo == hi) {
                /* 3 MC (CLR A + 2 MOV direct, A) vs 4 MC (2 MOV direct, #imm) */
                if (lo == 0u) fprintf(out, "\tCLR A\n");
                else          fprintf(out, "\tMOV A, #0x%02X\n", (unsigned)lo);
                fprintf(out, "\tMOV %s, A\n\tMOV %s, A\n", reg_dir(d, false), reg_dir(d, true));
            } else {
                fprintf(out, "\tMOV %s, #0x%02X\n", reg_op(d, false), (unsigned)lo);
                fprintf(out, "\tMOV %s, #0x%02X\n", reg_op(d, true), (unsigned)hi);
            }
            state_kill_reg(ctx, d);
            ctx->reg_imm_ok[didx] = true;
            ctx->reg_imm[didx]    = v;
            return;
        }

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d == s) return;
            uint32_t sidx = (uint32_t)s & 15u;
            uint32_t didx = (uint32_t)d & 15u;
            bool s_imm_ok = ctx->reg_imm_ok[sidx];
            uint16_t s_imm = ctx->reg_imm[sidx];
            bool s_sym_ok = ctx->reg_sym_ok[sidx];
            const char *s_sym = ctx->reg_sym[sidx];
            int64_t s_soff = ctx->reg_sym_off[sidx];
            if (s_imm_ok) {
                uint8_t lo = (uint8_t)(s_imm & 0xFFu);
                uint8_t hi = (uint8_t)((s_imm >> 8u) & 0xFFu);
                if (reg_is_bank0(d)) {
                    /* MOV Rn, #imm is 1 MC each (2 MC total) vs MOV Rn, dir (4 MC total)! */
                    fprintf(out, "\tMOV %s, #0x%02X\n\tMOV %s, #0x%02X\n",
                            reg_op(d, false), (unsigned)lo, reg_op(d, true), (unsigned)hi);
                } else if (lo == hi) {
                    if (lo == 0u) fprintf(out, "\tCLR A\n");
                    else          fprintf(out, "\tMOV A, #0x%02X\n", (unsigned)lo);
                    fprintf(out, "\tMOV %s, A\n\tMOV %s, A\n", reg_dir(d, false), reg_dir(d, true));
                } else {
                    emit_mov_byte(out, d, false, s, false);
                    emit_mov_byte(out, d, true, s, true);
                }
            } else {
                emit_mov_byte(out, d, false, s, false);
                emit_mov_byte(out, d, true, s, true);
            }
            state_kill_reg(ctx, d);
            if (s_imm_ok) { ctx->reg_imm_ok[didx] = true; ctx->reg_imm[didx] = s_imm; }
            if (s_sym_ok) { ctx->reg_sym_ok[didx] = true; ctx->reg_sym[didx] = s_sym; ctx->reg_sym_off[didx] = s_soff; }
            return;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t didx = (uint32_t)d & 15u;
            fprintf(out, "\tMOV %s, #lo(", reg_op(d, false));
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, i8051_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputs(")\n", out);
            fprintf(out, "\tMOV %s, #hi(", reg_op(d, true));
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, i8051_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputs(")\n", out);
            state_kill_reg(ctx, d);
            ctx->reg_sym_ok[didx]  = true;
            ctx->reg_sym[didx]     = ins->ops[1].u.sym.name;
            ctx->reg_sym_off[didx] = off;
            return;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            emit_load_dptr(ctx, b, disp);
            if (ins->width == 1u) {
                fprintf(out, "\tMOVX A, @DPTR\n");
                fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
                fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
            } else {
                fprintf(out, "\tMOVX A, @DPTR\n");
                fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
                fprintf(out, "\tINC DPTR\n");
                dptr_advance_1(ctx);
                fprintf(out, "\tMOVX A, @DPTR\n");
                fprintf(out, "\tMOV %s, A\n", reg_op(d, true));
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t sidx = (uint32_t)s & 15u;
            emit_load_dptr(ctx, b, disp);
            if (ctx->reg_imm_ok[sidx]) {
                uint16_t v = ctx->reg_imm[sidx];
                uint8_t lo = (uint8_t)(v & 0xFFu);
                uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
                if (lo == 0u) fprintf(out, "\tCLR A\n");
                else          fprintf(out, "\tMOV A, #0x%02X\n", (unsigned)lo);
                fprintf(out, "\tMOVX @DPTR, A\n");
                if (ins->width == 2u) {
                    fprintf(out, "\tINC DPTR\n");
                    dptr_advance_1(ctx);
                    if (hi != lo) {
                        if (hi == 0u) fprintf(out, "\tCLR A\n");
                        else          fprintf(out, "\tMOV A, #0x%02X\n", (unsigned)hi);
                    }
                    fprintf(out, "\tMOVX @DPTR, A\n");
                }
                return;
            }
            if (ins->width == 1u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(s, false));
                fprintf(out, "\tMOVX @DPTR, A\n");
            } else {
                fprintf(out, "\tMOV A, %s\n", reg_op(s, false));
                fprintf(out, "\tMOVX @DPTR, A\n");
                fprintf(out, "\tINC DPTR\n");
                dptr_advance_1(ctx);
                fprintf(out, "\tMOV A, %s\n", reg_op(s, true));
                fprintf(out, "\tMOVX @DPTR, A\n");
            }
            return;
        }

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            fprintf(out, "\tPUSH %s\n\tPUSH %s\n", reg_dir(r, false), reg_dir(r, true));
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            fprintf(out, "\tPOP %s\n\tPOP %s\n", reg_dir(r, true), reg_dir(r, false));
            state_kill_reg(ctx, r);
            return;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            emit_mov_byte(out, d, false, I8051_SP, false);
            emit_mov_byte(out, d, true, I8051_SP, true);
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_OUT_SP: {
            MPReg s = ins->ops[0].u.preg;
            emit_mov_byte(out, I8051_SP, false, s, false);
            emit_mov_byte(out, I8051_SP, true, s, true);
            state_kill_reg(ctx, I8051_SP);
            return;
        }

        case MI_AVR_ADJ_SP: {
            uint16_t uimm = (uint16_t)(int16_t)ins->ops[0].u.imm;
            if (uimm == 0u) return;
            uint8_t lo = (uint8_t)(uimm & 0xFFu);
            uint8_t hi = (uint8_t)((uimm >> 8u) & 0xFFu);
            if (lo == 0u) {
                fprintf(out, "\tMOV A, %s\n\tADD A, #0x%02X\n\tMOV %s, A\n",
                        reg_dir(I8051_SP, true), (unsigned)hi, reg_dir(I8051_SP, true));
            } else {
                fprintf(out, "\tMOV A, %s\n\tADD A, #0x%02X\n\tMOV %s, A\n",
                        reg_dir(I8051_SP, false), (unsigned)lo, reg_dir(I8051_SP, false));
                fprintf(out, "\tMOV A, %s\n\tADDC A, #0x%02X\n\tMOV %s, A\n",
                        reg_dir(I8051_SP, true), (unsigned)hi, reg_dir(I8051_SP, true));
            }
            state_kill_reg(ctx, I8051_SP);
            return;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
            fprintf(out, "\tADD A, %s\n", reg_op(b, false));
            fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
            if (ins->width == 2u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(a, true));
                fprintf(out, "\tADDC A, %s\n", reg_op(b, true));
                fprintf(out, "\tMOV %s, A\n", reg_op(d, true));
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (a == b) {
                fprintf(out, "\tMOV %s, #0\n", reg_op(d, false));
                if (ins->width == 2u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                state_kill_reg(ctx, d);
                if (ins->width == 2u) {
                    uint32_t didx = (uint32_t)d & 15u;
                    ctx->reg_imm_ok[didx] = true;
                    ctx->reg_imm[didx] = 0u;
                }
                return;
            }
            fprintf(out, "\tCLR C\n");
            fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
            fprintf(out, "\tSUBB A, %s\n", reg_op(b, false));
            fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
            if (ins->width == 2u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(a, true));
                fprintf(out, "\tSUBB A, %s\n", reg_op(b, true));
                fprintf(out, "\tMOV %s, A\n", reg_op(d, true));
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            int16_t simm = (int16_t)ins->ops[2].u.imm;
            uint16_t uimm = (uint16_t)simm;
            uint8_t lo = (uint8_t)(uimm & 0xFFu);
            uint8_t hi = (uint8_t)((uimm >> 8u) & 0xFFu);
            uint32_t aidx = (uint32_t)a & 15u;
            uint32_t didx = (uint32_t)d & 15u;
            bool a_sym_ok = (ins->width == 2u) && ctx->reg_sym_ok[aidx];
            const char *a_sym = ctx->reg_sym[aidx];
            int64_t a_soff = ctx->reg_sym_off[aidx];
            if (ins->width == 1u) {
                if (d == a && lo == 1u) {
                    fprintf(out, "\tINC %s\n", reg_op(d, false));
                } else if (d == a && lo == 0xFFu) {
                    fprintf(out, "\tDEC %s\n", reg_op(d, false));
                } else if (lo == 0u) {
                    emit_mov_byte(out, d, false, a, false);
                } else {
                    fprintf(out, "\tMOV A, %s\n\tADD A, #0x%02X\n\tMOV %s, A\n",
                            reg_op(a, false), (unsigned)lo, reg_op(d, false));
                }
                state_kill_reg(ctx, d);
                return;
            }
            if (uimm == 0u) {
                if (d != a) {
                    emit_mov_byte(out, d, false, a, false);
                    emit_mov_byte(out, d, true, a, true);
                    state_kill_reg(ctx, d);
                    if (a_sym_ok) { ctx->reg_sym_ok[didx] = true; ctx->reg_sym[didx] = a_sym; ctx->reg_sym_off[didx] = a_soff; }
                }
                return;
            }
            if (d == a && uimm == 1u) {
                /* INC lo (1 MC) + MOV A, lo (1 MC) + JNZ skip (2 MC) + INC hi (1 MC) = 4 MC common! */
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\tINC %s\n", reg_op(d, false));
                fprintf(out, "\tMOV A, %s\n\tJNZ %sinc_%u\n\tINC %s\n%sinc_%u:\n",
                        reg_op(d, false), lp, seq, reg_op(d, true), lp, seq);
            } else if (d == a && uimm == 0xFFFFu) {
                /* 16-bit DEC: if lo == 0 then DEC hi; DEC lo (4 MC common!) */
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\tMOV A, %s\n\tJNZ %sdec_%u\n\tDEC %s\n%sdec_%u:\n\tDEC %s\n",
                        reg_op(d, false), lp, seq, reg_op(d, true), lp, seq, reg_op(d, false));
            } else if (lo == 0u) {
                emit_mov_byte(out, d, false, a, false);
                fprintf(out, "\tMOV A, %s\n\tADD A, #0x%02X\n\tMOV %s, A\n",
                        reg_op(a, true), (unsigned)hi, reg_op(d, true));
            } else {
                fprintf(out, "\tMOV A, %s\n\tADD A, #0x%02X\n\tMOV %s, A\n",
                        reg_op(a, false), (unsigned)lo, reg_op(d, false));
                fprintf(out, "\tMOV A, %s\n\tADDC A, #0x%02X\n\tMOV %s, A\n",
                        reg_op(a, true), (unsigned)hi, reg_op(d, true));
            }
            state_kill_reg(ctx, d);
            if (a_sym_ok) {
                ctx->reg_sym_ok[didx]  = true;
                ctx->reg_sym[didx]     = a_sym;
                ctx->reg_sym_off[didx] = a_soff + (int64_t)simm;
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->op == MI_AVR_XOR && a == b) {
                fprintf(out, "\tMOV %s, #0\n", reg_op(d, false));
                if (ins->width == 2u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                state_kill_reg(ctx, d);
                if (ins->width == 2u) {
                    uint32_t didx = (uint32_t)d & 15u;
                    ctx->reg_imm_ok[didx] = true;
                    ctx->reg_imm[didx] = 0u;
                }
                return;
            }
            const char *mn = (ins->op == MI_AVR_AND) ? "ANL"
                           : (ins->op == MI_AVR_OR)  ? "ORL" : "XRL";
            /* Direct-to-IRAM 2-MC optimization when d == a or d == b:
             * MOV A, other (1 MC) + ANL/ORL/XRL direct_d, A (1 MC) = 2 MC per byte! */
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                fprintf(out, "\tMOV A, %s\n\t%s %s, A\n", reg_op(other, false), mn, reg_dir(d, false));
                if (ins->width == 2u) {
                    fprintf(out, "\tMOV A, %s\n\t%s %s, A\n", reg_op(other, true), mn, reg_dir(d, true));
                }
            } else {
                fprintf(out, "\tMOV A, %s\n\t%s A, %s\n\tMOV %s, A\n",
                        reg_op(a, false), mn, reg_op(b, false), reg_op(d, false));
                if (ins->width == 2u) {
                    fprintf(out, "\tMOV A, %s\n\t%s A, %s\n\tMOV %s, A\n",
                            reg_op(a, true), mn, reg_op(b, true), reg_op(d, true));
                }
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
            uint8_t lo = (uint8_t)(imm & 0xFFu);
            uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
            const char *mn = (ins->op == MI_AVR_ANDI) ? "ANL"
                           : (ins->op == MI_AVR_ORI)  ? "ORL" : "XRL";
            uint32_t nb_bytes = (ins->width == 1u) ? 1u : 2u;
            for (uint32_t bi = 0u; bi < nb_bytes; ++bi) {
                bool is_hi = (bi == 1u);
                uint8_t iv = is_hi ? hi : lo;
                if (ins->op == MI_AVR_ANDI) {
                    if (iv == 0x00u) {
                        fprintf(out, "\tMOV %s, #0\n", reg_op(d, is_hi));
                    } else if (iv == 0xFFu) {
                        emit_mov_byte(out, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        fprintf(out, "\tANL %s, #0x%02X\n", reg_dir(d, is_hi), (unsigned)iv);
                    } else {
                        fprintf(out, "\tMOV A, %s\n\tANL A, #0x%02X\n\tMOV %s, A\n",
                                reg_op(a, is_hi), (unsigned)iv, reg_op(d, is_hi));
                    }
                } else if (ins->op == MI_AVR_ORI) {
                    if (iv == 0xFFu) {
                        fprintf(out, "\tMOV %s, #0xFF\n", reg_op(d, is_hi));
                    } else if (iv == 0x00u) {
                        emit_mov_byte(out, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        fprintf(out, "\tORL %s, #0x%02X\n", reg_dir(d, is_hi), (unsigned)iv);
                    } else {
                        fprintf(out, "\tMOV A, %s\n\tORL A, #0x%02X\n\tMOV %s, A\n",
                                reg_op(a, is_hi), (unsigned)iv, reg_op(d, is_hi));
                    }
                } else {
                    if (iv == 0x00u) {
                        emit_mov_byte(out, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        fprintf(out, "\t%s %s, #0x%02X\n", mn, reg_dir(d, is_hi), (unsigned)iv);
                    } else {
                        fprintf(out, "\tMOV A, %s\n\t%s A, #0x%02X\n\tMOV %s, A\n",
                                reg_op(a, is_hi), mn, (unsigned)iv, reg_op(d, is_hi));
                    }
                }
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
                fprintf(out, "\tMOV B, %s\n", reg_op(b, false));
                fprintf(out, "\tMUL AB\n");
                fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
                state_kill_reg(ctx, d);
                return;
            }
            /* Hardware 16x16->16 multiply using 3x MUL AB (~29 MC, safe for any d/a/b aliasing). */
            fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
            fprintf(out, "\tMOV B, %s\n", reg_op(b, false));
            fprintf(out, "\tMUL AB\n");
            fprintf(out, "\tMOV 0x%02X, A\n", (unsigned)I8051_T0);
            fprintf(out, "\tMOV 0x%02X, B\n", (unsigned)I8051_T1);
            fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
            fprintf(out, "\tMOV B, %s\n", reg_op(b, true));
            fprintf(out, "\tMUL AB\n");
            fprintf(out, "\tADD A, 0x%02X\n", (unsigned)I8051_T1);
            fprintf(out, "\tMOV 0x%02X, A\n", (unsigned)I8051_T1);
            fprintf(out, "\tMOV A, %s\n", reg_op(a, true));
            fprintf(out, "\tMOV B, %s\n", reg_op(b, false));
            fprintf(out, "\tMUL AB\n");
            fprintf(out, "\tADD A, 0x%02X\n", (unsigned)I8051_T1);
            fprintf(out, "\tMOV %s, A\n", reg_op(d, true));
            fprintf(out, "\tMOV A, 0x%02X\n", (unsigned)I8051_T0);
            fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            /* Hardware 16x16->32 multiply (unsigned or signed) using 4x MUL AB into T0..T3. */
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg a = ins->ops[2].u.preg, b = ins->ops[3].u.preg;
            /* Step 1: a_lo * b_lo -> T0:T1 */
            fprintf(out, "\tMOV A, %s\n\tMOV B, %s\n\tMUL AB\n", reg_op(a, false), reg_op(b, false));
            fprintf(out, "\tMOV 0x%02X, A\n\tMOV 0x%02X, B\n", (unsigned)I8051_T0, (unsigned)I8051_T1);
            /* Step 2: a_lo * b_hi -> add to T1, T2 = B + C (cannot carry past T2) */
            fprintf(out, "\tMOV A, %s\n\tMOV B, %s\n\tMUL AB\n", reg_op(a, false), reg_op(b, true));
            fprintf(out, "\tADD A, 0x%02X\n\tMOV 0x%02X, A\n", (unsigned)I8051_T1, (unsigned)I8051_T1);
            fprintf(out, "\tCLR A\n\tADDC A, B\n\tMOV 0x%02X, A\n", (unsigned)I8051_T2);
            /* Step 3: a_hi * b_lo -> add to T1, B+C to T2, C to T3 */
            fprintf(out, "\tMOV A, %s\n\tMOV B, %s\n\tMUL AB\n", reg_op(a, true), reg_op(b, false));
            fprintf(out, "\tADD A, 0x%02X\n\tMOV 0x%02X, A\n", (unsigned)I8051_T1, (unsigned)I8051_T1);
            fprintf(out, "\tMOV A, 0x%02X\n\tADDC A, B\n\tMOV 0x%02X, A\n", (unsigned)I8051_T2, (unsigned)I8051_T2);
            fprintf(out, "\tCLR A\n\tADDC A, #0\n\tMOV 0x%02X, A\n", (unsigned)I8051_T3);
            /* Step 4: a_hi * b_hi -> add to T2:T3 */
            fprintf(out, "\tMOV A, %s\n\tMOV B, %s\n\tMUL AB\n", reg_op(a, true), reg_op(b, true));
            fprintf(out, "\tADD A, 0x%02X\n\tMOV 0x%02X, A\n", (unsigned)I8051_T2, (unsigned)I8051_T2);
            fprintf(out, "\tMOV A, 0x%02X\n\tADDC A, B\n\tMOV 0x%02X, A\n", (unsigned)I8051_T3, (unsigned)I8051_T3);
            if (ins->is_signed) {
                uint32_t seq = ctx->local_seq++;
                /* If a < 0: T2:T3 -= b */
                fprintf(out, "\tMOV A, %s\n\tJNB 0xE7, %smws1_%u\n", reg_op(a, true), lp, seq);
                fprintf(out, "\tCLR C\n\tMOV A, 0x%02X\n\tSUBB A, %s\n\tMOV 0x%02X, A\n",
                        (unsigned)I8051_T2, reg_op(b, false), (unsigned)I8051_T2);
                fprintf(out, "\tMOV A, 0x%02X\n\tSUBB A, %s\n\tMOV 0x%02X, A\n",
                        (unsigned)I8051_T3, reg_op(b, true), (unsigned)I8051_T3);
                fprintf(out, "%smws1_%u:\n", lp, seq);
                /* If b < 0: T2:T3 -= a */
                fprintf(out, "\tMOV A, %s\n\tJNB 0xE7, %smws2_%u\n", reg_op(b, true), lp, seq);
                fprintf(out, "\tCLR C\n\tMOV A, 0x%02X\n\tSUBB A, %s\n\tMOV 0x%02X, A\n",
                        (unsigned)I8051_T2, reg_op(a, false), (unsigned)I8051_T2);
                fprintf(out, "\tMOV A, 0x%02X\n\tSUBB A, %s\n\tMOV 0x%02X, A\n",
                        (unsigned)I8051_T3, reg_op(a, true), (unsigned)I8051_T3);
                fprintf(out, "%smws2_%u:\n", lp, seq);
            }
            /* Write results T0:T1 -> dlo, T2:T3 -> dhi */
            fprintf(out, "\tMOV %s, 0x%02X\n\tMOV %s, 0x%02X\n",
                    reg_op(dlo, false), (unsigned)I8051_T0, reg_op(dlo, true), (unsigned)I8051_T1);
            fprintf(out, "\tMOV %s, 0x%02X\n\tMOV %s, 0x%02X\n",
                    reg_op(dhi, false), (unsigned)I8051_T2, reg_op(dhi, true), (unsigned)I8051_T3);
            state_kill_reg(ctx, dlo);
            state_kill_reg(ctx, dhi);
            return;
        }

        case MI_AVR_ADD32: {
            /* 32-bit hardware carry-chained addition (12 MC vs 27 MC!):
             *   dlo = alo + blo;  dhi = ahi + bhi + CY
             * ops[4] (blo) and ops[5] (bhi) may each be MOP_PREG or MOP_IMM. */
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg alo = ins->ops[2].u.preg, ahi = ins->ops[3].u.preg;
            bool blo_imm = (ins->ops[4].kind == MOP_IMM);
            bool bhi_imm = (ins->ops[5].kind == MOP_IMM);
            uint16_t bv_lo = blo_imm ? (uint16_t)(ins->ops[4].u.imm & 0xFFFF) : 0u;
            uint16_t bv_hi = bhi_imm ? (uint16_t)(ins->ops[5].u.imm & 0xFFFF) : 0u;
            MPReg blo_r = blo_imm ? I8051_R0 : ins->ops[4].u.preg;
            MPReg bhi_r = bhi_imm ? I8051_R0 : ins->ops[5].u.preg;
            bool defer_dlo = (dlo == ahi || (!bhi_imm && dlo == bhi_r));

            /* Byte 0 */
            fprintf(out, "\tMOV A, %s\n", reg_op(alo, false));
            if (blo_imm) fprintf(out, "\tADD A, #0x%02X\n", (unsigned)(bv_lo & 0xFFu));
            else         fprintf(out, "\tADD A, %s\n", reg_op(blo_r, false));
            if (defer_dlo) fprintf(out, "\tMOV 0x%02X, A\n", (unsigned)I8051_T0);
            else           fprintf(out, "\tMOV %s, A\n", reg_op(dlo, false));

            /* Byte 1 */
            fprintf(out, "\tMOV A, %s\n", reg_op(alo, true));
            if (blo_imm) fprintf(out, "\tADDC A, #0x%02X\n", (unsigned)((bv_lo >> 8u) & 0xFFu));
            else         fprintf(out, "\tADDC A, %s\n", reg_op(blo_r, true));
            if (defer_dlo) fprintf(out, "\tMOV 0x%02X, A\n", (unsigned)I8051_T1);
            else           fprintf(out, "\tMOV %s, A\n", reg_op(dlo, true));

            /* Byte 2 (chains hardware CY from byte 1!) */
            fprintf(out, "\tMOV A, %s\n", reg_op(ahi, false));
            if (bhi_imm) fprintf(out, "\tADDC A, #0x%02X\n", (unsigned)(bv_hi & 0xFFu));
            else         fprintf(out, "\tADDC A, %s\n", reg_op(bhi_r, false));
            fprintf(out, "\tMOV %s, A\n", reg_op(dhi, false));

            /* Byte 3 (chains hardware CY from byte 2!) */
            fprintf(out, "\tMOV A, %s\n", reg_op(ahi, true));
            if (bhi_imm) fprintf(out, "\tADDC A, #0x%02X\n", (unsigned)((bv_hi >> 8u) & 0xFFu));
            else         fprintf(out, "\tADDC A, %s\n", reg_op(bhi_r, true));
            fprintf(out, "\tMOV %s, A\n", reg_op(dhi, true));

            if (defer_dlo) {
                fprintf(out, "\tMOV %s, 0x%02X\n\tMOV %s, 0x%02X\n",
                        reg_op(dlo, false), (unsigned)I8051_T0,
                        reg_op(dlo, true),  (unsigned)I8051_T1);
            }
            state_kill_reg(ctx, dlo);
            state_kill_reg(ctx, dhi);
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint8_t w = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (s == 0u) {
                emit_mov_byte(out, d, false, a, false);
                if (w == 2u) emit_mov_byte(out, d, true, a, true);
                if (d != a) state_kill_reg(ctx, d);
                return;
            }
            /* Native 8-bit constant shifts! */
            if (w == 1u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
                if (ins->op == MI_AVR_SHLI) {
                    if (s >= 4u) {
                        fprintf(out, "\tSWAP A\n\tANL A, #0xF0\n");
                        s -= 4u;
                    }
                    for (uint32_t k = 0u; k < s; ++k) fprintf(out, "\tADD A, ACC\n");
                } else if (ins->op == MI_AVR_SHRI) {
                    if (s >= 4u) {
                        fprintf(out, "\tSWAP A\n\tANL A, #0x0F\n");
                        s -= 4u;
                    }
                    for (uint32_t k = 0u; k < s; ++k) fprintf(out, "\tCLR C\n\tRRC A\n");
                } else { /* SARI 8-bit */
                    if (s == 7u) {
                        fprintf(out, "\tRLC A\n\tSUBB A, ACC\n");
                    } else {
                        for (uint32_t k = 0u; k < s; ++k) {
                            fprintf(out, "\tMOV C, 0xE7\n\tRRC A\n");
                        }
                    }
                }
                fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
                state_kill_reg(ctx, d);
                return;
            }
            /* 16-bit constant shifts with fast byte-shift / SWAP / rotate / sign-broadcast paths! */
            if (s == 1u) {
                /* Direct a -> d shift by 1 (zero pre-copy, safe when d == a!) */
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n",
                            reg_op(a, false), reg_op(d, false));
                    fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, true));
                } else if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                            reg_op(a, false), reg_op(d, false));
                } else {
                    fprintf(out, "\tMOV A, %s\n\tMOV C, 0xE7\n\tRRC A\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                            reg_op(a, false), reg_op(d, false));
                }
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 7u && ins->op == MI_AVR_SHLI) {
                /* 8 MC: (a << 7) via 1-bit RRC across byte swap! */
                fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n"
                             "\tCLR A\n\tRRC A\n\tMOV %s, A\n",
                        reg_op(a, true), reg_op(a, false), reg_op(d, true), reg_op(d, false));
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 7u && ins->op == MI_AVR_SHRI) {
                /* 8 MC: (a >> 7) via 1-bit RLC across byte swap! */
                fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n"
                             "\tCLR A\n\tRLC A\n\tMOV %s, A\n",
                        reg_op(a, false), reg_op(a, true), reg_op(d, false), reg_op(d, true));
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 6u && ins->op == MI_AVR_SHLI) {
                /* 13 MC: (a << 6) via 2x RR + mask! */
                fprintf(out, "\tMOV A, %s\n\tRR A\n\tRR A\n\tANL A, #0xC0\n\tMOV B, A\n",
                        reg_op(a, true));
                fprintf(out, "\tMOV A, %s\n\tRR A\n\tRR A\n\tMOV %s, A\n\tANL A, #0x3F\n"
                             "\tORL A, B\n\tMOV %s, A\n\tANL %s, #0xC0\n",
                        reg_op(a, false), reg_op(d, false), reg_op(d, true), reg_dir(d, false));
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 6u && ins->op == MI_AVR_SHRI) {
                /* 13 MC: (a >> 6) via 2x RL + mask! */
                fprintf(out, "\tMOV A, %s\n\tRL A\n\tRL A\n\tANL A, #0x03\n\tMOV B, A\n",
                        reg_op(a, false));
                fprintf(out, "\tMOV A, %s\n\tRL A\n\tRL A\n\tMOV %s, A\n\tANL A, #0xFC\n"
                             "\tORL A, B\n\tMOV %s, A\n\tANL %s, #0x03\n",
                        reg_op(a, true), reg_op(d, true), reg_op(d, false), reg_dir(d, true));
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 8u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_mov_byte(out, d, true, a, false);
                    fprintf(out, "\tMOV %s, #0\n", reg_op(d, false));
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_mov_byte(out, d, false, a, true);
                    fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                } else {
                    fprintf(out, "\tMOV A, %s\n\tMOV %s, A\n\tRLC A\n\tSUBB A, ACC\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, false), reg_op(d, true));
                }
                state_kill_reg(ctx, d);
                return;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    fprintf(out, "\tMOV A, %s\n\tRLC A\n\tSUBB A, ACC\n\tMOV %s, A\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, false), reg_op(d, true));
                    state_kill_reg(ctx, d);
                    return;
                }
                if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tMOV A, %s\n\tRLC A\n\tCLR A\n\tRLC A\n\tMOV %s, A\n\tMOV %s, #0\n",
                            reg_op(a, true), reg_op(d, false), reg_op(d, true));
                    state_kill_reg(ctx, d);
                    return;
                }
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tCLR A\n\tRRC A\n\tMOV %s, A\n\tMOV %s, #0\n",
                            reg_op(a, false), reg_op(d, true), reg_op(d, false));
                    state_kill_reg(ctx, d);
                    return;
                }
            }
            if (s > 8u) {
                uint32_t r = s - 8u;
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
                    if (r >= 4u) { fprintf(out, "\tSWAP A\n\tANL A, #0xF0\n"); r -= 4u; }
                    for (uint32_t k = 0u; k < r; ++k) fprintf(out, "\tADD A, ACC\n");
                    fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(d, true), reg_op(d, false));
                } else if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tMOV A, %s\n", reg_op(a, true));
                    if (r >= 4u) { fprintf(out, "\tSWAP A\n\tANL A, #0x0F\n"); r -= 4u; }
                    for (uint32_t k = 0u; k < r; ++k) fprintf(out, "\tCLR C\n\tRRC A\n");
                    fprintf(out, "\tMOV %s, A\n\tMOV %s, #0\n", reg_op(d, false), reg_op(d, true));
                } else {
                    fprintf(out, "\tMOV A, %s\n", reg_op(a, true));
                    for (uint32_t k = 0u; k < r; ++k) fprintf(out, "\tMOV C, 0xE7\n\tRRC A\n");
                    fprintf(out, "\tMOV %s, A\n\tRLC A\n\tSUBB A, ACC\n\tMOV %s, A\n",
                            reg_op(d, false), reg_op(d, true));
                }
                state_kill_reg(ctx, d);
                return;
            }
            /* 2 <= s <= 7 on 16-bit */
            if ((s == 4u || s == 5u) && (ins->op == MI_AVR_SHLI || ins->op == MI_AVR_SHRI)) {
                /* SWAP nibble 16-bit shift by 4 (~11 MC) or 5 (~17 MC vs 48-53 MC loop!) */
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tMOV A, %s\n\tSWAP A\n\tANL A, #0xF0\n\tMOV B, A\n", reg_op(a, true));
                    fprintf(out, "\tMOV A, %s\n\tSWAP A\n\tMOV %s, A\n\tANL A, #0x0F\n\tORL A, B\n\tMOV %s, A\n",
                            reg_op(a, false), reg_op(d, false), reg_op(d, true));
                    fprintf(out, "\tANL %s, #0xF0\n", reg_dir(d, false));
                    if (s == 5u) {
                        fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                        fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                    }
                } else {
                    fprintf(out, "\tMOV A, %s\n\tSWAP A\n\tANL A, #0x0F\n\tMOV B, A\n", reg_op(a, false));
                    fprintf(out, "\tMOV A, %s\n\tSWAP A\n\tMOV %s, A\n\tANL A, #0xF0\n\tORL A, B\n\tMOV %s, A\n",
                            reg_op(a, true), reg_op(d, true), reg_op(d, false));
                    fprintf(out, "\tANL %s, #0x0F\n", reg_dir(d, true));
                    if (s == 5u) {
                        fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                        fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                    }
                }
                state_kill_reg(ctx, d);
                return;
            }
            if (s <= 3u) {
                /* First iteration reads directly from a -> d (saves 4-MC pre-copy!) */
                for (uint32_t k = 0u; k < s; ++k) {
                    MPReg src = (k == 0u) ? a : d;
                    if (ins->op == MI_AVR_SHLI) {
                        fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n",
                                reg_op(src, false), reg_op(d, false));
                        fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n",
                                reg_op(src, true), reg_op(d, true));
                    } else if (ins->op == MI_AVR_SHRI) {
                        fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                                reg_op(src, true), reg_op(d, true));
                        fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                                reg_op(src, false), reg_op(d, false));
                    } else {
                        fprintf(out, "\tMOV A, %s\n\tMOV C, 0xE7\n\tRRC A\n\tMOV %s, A\n",
                                reg_op(src, true), reg_op(d, true));
                        fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n",
                                reg_op(src, false), reg_op(d, false));
                    }
                }
            } else {
                if (d != a) {
                    emit_mov_byte(out, d, false, a, false);
                    emit_mov_byte(out, d, true, a, true);
                }
                /* DJNZ loop for remaining s in 4..7 */
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\tMOV 0x%02X, #%u\n", (unsigned)I8051_T0, (unsigned)s);
                fprintf(out, "%sshc_%u:\n", lp, seq);
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                    fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                } else if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                } else {
                    fprintf(out, "\tMOV A, %s\n\tMOV C, 0xE7\n\tRRC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                }
                fprintf(out, "\tDJNZ 0x%02X, %sshc_%u\n", (unsigned)I8051_T0, lp, seq);
            }
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            uint8_t w = ins->width;
            uint32_t seq = ctx->local_seq++;
            /* Copy count to T0 BEFORE writing d (safe if d == cnt!) */
            fprintf(out, "\tMOV A, %s\n\tANL A, #%u\n\tMOV 0x%02X, A\n",
                    reg_op(cnt, false), (w == 1u) ? 7u : 15u, (unsigned)I8051_T0);
            if (d != a) {
                emit_mov_byte(out, d, false, a, false);
                if (w == 2u) emit_mov_byte(out, d, true, a, true);
            }
            fprintf(out, "\tMOV A, 0x%02X\n\tJZ %sshv_d_%u\n", (unsigned)I8051_T0, lp, seq);
            fprintf(out, "%sshv_l_%u:\n", lp, seq);
            if (w == 1u) {
                if (ins->op == MI_AVR_SHL) {
                    fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                } else if (ins->op == MI_AVR_SHR) {
                    fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                } else {
                    fprintf(out, "\tMOV A, %s\n\tMOV C, 0xE7\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                }
            } else {
                if (ins->op == MI_AVR_SHL) {
                    fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                    fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                } else if (ins->op == MI_AVR_SHR) {
                    fprintf(out, "\tCLR C\n\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                } else {
                    fprintf(out, "\tMOV A, %s\n\tMOV C, 0xE7\n\tRRC A\n\tMOV %s, A\n", reg_op(d, true), reg_op(d, true));
                    fprintf(out, "\tMOV A, %s\n\tRRC A\n\tMOV %s, A\n", reg_op(d, false), reg_op(d, false));
                }
            }
            fprintf(out, "\tDJNZ 0x%02X, %sshv_l_%u\n", (unsigned)I8051_T0, lp, seq);
            fprintf(out, "%sshv_d_%u:\n", lp, seq);
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            emit_mov_byte(out, d, false, a, false);
            fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            fprintf(out, "\tMOV A, %s\n", reg_op(a, false));
            if (d != a) fprintf(out, "\tMOV %s, A\n", reg_op(d, false));
            fprintf(out, "\tRLC A\n\tSUBB A, ACC\n\tMOV %s, A\n", reg_op(d, true));
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_CMP_SET:
            emit_cmp_set(out, ctx, ins->width, ins->ops[0].u.preg,
                         ins->ops[1].u.preg, &ins->ops[2], ins->ops[3].u.cond, lp);
            state_kill_reg(ctx, ins->ops[0].u.preg);
            return;

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            if ((ins->aux_id & 0x10u) != 0u) {
                /* MSB-carry-shift conditional ALU-imm (CRC-16 / LFSR):
                 *   d = (base << 1); if (CY ==/!= 0) d OP= imm; (8 MC false / 12 MC true!) */
                MPReg base = ins->ops[1].u.preg;
                uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
                uint32_t akind = (ins->aux_id >> 1u) & 7u;
                bool apply_on_nc = ((ins->aux_id & 1u) != 0u);
                const char *mn = (akind == 1u) ? "XRL" : (akind == 2u) ? "ORL" : "ANL";
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\tMOV A, %s\n\tADD A, ACC\n\tMOV %s, A\n",
                        reg_op(base, false), reg_op(d, false));
                fprintf(out, "\tMOV A, %s\n\tRLC A\n\tMOV %s, A\n",
                        reg_op(base, true), reg_op(d, true));
                fprintf(out, "\t%s %ssel_d_%u\n", apply_on_nc ? "JC" : "JNC", lp, seq);
                uint8_t lo = (uint8_t)(imm & 0xFFu);
                uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
                if (akind == 3u) {
                    if (lo == 0u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, false));
                    else if (lo != 0xFFu) fprintf(out, "\tANL %s, #0x%02X\n", reg_dir(d, false), (unsigned)lo);
                    if (hi == 0u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                    else if (hi != 0xFFu) fprintf(out, "\tANL %s, #0x%02X\n", reg_dir(d, true), (unsigned)hi);
                } else {
                    if (lo != 0u) fprintf(out, "\t%s %s, #0x%02X\n", mn, reg_dir(d, false), (unsigned)lo);
                    if (hi != 0u) fprintf(out, "\t%s %s, #0x%02X\n", mn, reg_dir(d, true), (unsigned)hi);
                }
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                state_kill_reg(ctx, d);
                return;
            }
            MPReg cond = ins->ops[1].u.preg;
            if (ins->aux_id != 0u) {
                /* Conditional in-place ALU-imm: d = (cond !=/== 0) ? (base OP imm) : base. */
                MPReg base = ins->ops[2].u.preg;
                uint16_t imm = (uint16_t)(ins->ops[3].u.imm & 0xFFFF);
                uint32_t akind = ins->aux_id >> 1u;
                bool apply_on_zero = ((ins->aux_id & 1u) != 0u);
                const char *mn = (akind == 1u) ? "XRL" : (akind == 2u) ? "ORL" : "ANL";
                uint32_t seq = ctx->local_seq++;
                /* Read cond into A BEFORE copying base -> d (emit_mov_byte never clobbers A,
                 * so this is 100% aliasing-safe even if d == cond!). */
                fprintf(out, "\tMOV A, %s\n", reg_op(cond, false));
                if (d != base) {
                    emit_mov_byte(out, d, false, base, false);
                    if (ins->width == 2u) emit_mov_byte(out, d, true, base, true);
                }
                fprintf(out, "\t%s %ssel_d_%u\n", apply_on_zero ? "JNZ" : "JZ", lp, seq);
                uint8_t lo = (uint8_t)(imm & 0xFFu);
                uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
                if (akind == 3u) {
                    if (lo == 0u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, false));
                    else if (lo != 0xFFu) fprintf(out, "\tANL %s, #0x%02X\n", reg_dir(d, false), (unsigned)lo);
                    if (ins->width == 2u) {
                        if (hi == 0u) fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                        else if (hi != 0xFFu) fprintf(out, "\tANL %s, #0x%02X\n", reg_dir(d, true), (unsigned)hi);
                    }
                } else {
                    if (lo != 0u) fprintf(out, "\t%s %s, #0x%02X\n", mn, reg_dir(d, false), (unsigned)lo);
                    if (ins->width == 2u && hi != 0u) {
                        fprintf(out, "\t%s %s, #0x%02X\n", mn, reg_dir(d, true), (unsigned)hi);
                    }
                }
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                state_kill_reg(ctx, d);
                return;
            }
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return;
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\tMOV A, %s\n", reg_op(cond, false));
            if (d == fv) {
                fprintf(out, "\tJZ %ssel_d_%u\n", lp, seq);
                emit_mov_byte(out, d, false, tv, false);
                if (ins->width == 2u) emit_mov_byte(out, d, true, tv, true);
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                state_kill_reg(ctx, d);
                return;
            }
            if (d == tv) {
                fprintf(out, "\tJNZ %ssel_d_%u\n", lp, seq);
                emit_mov_byte(out, d, false, fv, false);
                if (ins->width == 2u) emit_mov_byte(out, d, true, fv, true);
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                state_kill_reg(ctx, d);
                return;
            }
            fprintf(out, "\tJZ %ssel_f_%u\n", lp, seq);
            emit_mov_byte(out, d, false, tv, false);
            if (ins->width == 2u) emit_mov_byte(out, d, true, tv, true);
            fprintf(out, "\tSJMP %ssel_d_%u\n", lp, seq);
            fprintf(out, "%ssel_f_%u:\n", lp, seq);
            emit_mov_byte(out, d, false, fv, false);
            if (ins->width == 2u) emit_mov_byte(out, d, true, fv, true);
            fprintf(out, "%ssel_d_%u:\n", lp, seq);
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            fprintf(out, "\tPUSH 0xA8\n\tCLR 0xAF\n"); /* save IE, CLR EA */
            emit_load_dptr(ctx, p, 0);
            fprintf(out, "\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d, false));
            if (ins->width == 1u) {
                fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
            } else {
                fprintf(out, "\tINC DPTR\n\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d, true));
                dptr_advance_1(ctx);
            }
            fprintf(out, "\tPOP 0xA8\n"); /* restore IE */
            state_kill_reg(ctx, d);
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            fprintf(out, "\tPUSH 0xA8\n\tCLR 0xAF\n");
            emit_load_dptr(ctx, p, 0);
            fprintf(out, "\tMOV A, %s\n\tMOVX @DPTR, A\n", reg_op(v, false));
            if (ins->width == 2u) {
                fprintf(out, "\tINC DPTR\n\tMOV A, %s\n\tMOVX @DPTR, A\n", reg_op(v, true));
                dptr_advance_1(ctx);
            }
            fprintf(out, "\tPOP 0xA8\n");
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            state_reset_all(ctx);
            fprintf(out, "\tPUSH 0xA8\n\tCLR 0xAF\n");
            emit_load_dptr(ctx, p, 0);
            fprintf(out, "\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d, false));
            if (ins->width == 1u) {
                fprintf(out, "\tMOV %s, #0\n", reg_op(d, true));
                if (rop == PIR_RMW_XCHG) {
                    fprintf(out, "\tMOV A, %s\n", reg_op(v, false));
                } else {
                    if (rop == PIR_RMW_SUB) fprintf(out, "\tCLR C\n");
                    const char *mn = (rop == PIR_RMW_ADD) ? "ADD"
                                   : (rop == PIR_RMW_SUB) ? "SUBB"
                                   : (rop == PIR_RMW_AND) ? "ANL"
                                   : (rop == PIR_RMW_OR)  ? "ORL" : "XRL";
                    fprintf(out, "\t%s A, %s\n", mn, reg_op(v, false));
                }
                fprintf(out, "\tMOVX @DPTR, A\n\tPOP 0xA8\n");
                state_reset_all(ctx);
                return;
            }
            fprintf(out, "\tINC DPTR\n\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d, true));
            dptr_advance_1(ctx);
            if (rop == PIR_RMW_XCHG) {
                fprintf(out, "\tMOV 0x%02X, %s\n\tMOV 0x%02X, %s\n",
                        (unsigned)I8051_T0, reg_dir(v, false), (unsigned)I8051_T1, reg_dir(v, true));
            } else {
                const char *mn_lo = (rop == PIR_RMW_ADD) ? "ADD"
                                  : (rop == PIR_RMW_SUB) ? "SUBB"
                                  : (rop == PIR_RMW_AND) ? "ANL"
                                  : (rop == PIR_RMW_OR)  ? "ORL" : "XRL";
                const char *mn_hi = (rop == PIR_RMW_ADD) ? "ADDC" : mn_lo;
                if (rop == PIR_RMW_SUB) fprintf(out, "\tCLR C\n");
                fprintf(out, "\tMOV A, %s\n\t%s A, %s\n\tMOV 0x%02X, A\n",
                        reg_op(d, false), mn_lo, reg_op(v, false), (unsigned)I8051_T0);
                fprintf(out, "\tMOV A, %s\n\t%s A, %s\n\tMOV 0x%02X, A\n",
                        reg_op(d, true), mn_hi, reg_op(v, true), (unsigned)I8051_T1);
            }
            state_reset_all(ctx);
            emit_load_dptr(ctx, p, 0);
            fprintf(out, "\tMOV A, 0x%02X\n\tMOVX @DPTR, A\n", (unsigned)I8051_T0);
            fprintf(out, "\tINC DPTR\n\tMOV A, 0x%02X\n\tMOVX @DPTR, A\n", (unsigned)I8051_T1);
            fprintf(out, "\tPOP 0xA8\n");
            state_reset_all(ctx);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t seq = ctx->local_seq++;
            state_reset_all(ctx);
            fprintf(out, "\tPUSH 0xA8\n\tCLR 0xAF\n");
            emit_load_dptr(ctx, p, 0);
            fprintf(out, "\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d_old, false));
            if (ins->width == 1u) {
                fprintf(out, "\tMOV %s, #0\n", reg_op(d_old, true));
                fprintf(out, "\tXRL A, %s\n\tJNZ %scasf_%u\n", reg_op(exp, false), lp, seq);
                fprintf(out, "\tMOV A, %s\n\tMOVX @DPTR, A\n", reg_op(des, false));
            } else {
                fprintf(out, "\tINC DPTR\n\tMOVX A, @DPTR\n\tMOV %s, A\n", reg_op(d_old, true));
                fprintf(out, "\tMOV A, %s\n\tXRL A, %s\n\tJNZ %scasf_%u\n",
                        reg_op(d_old, false), reg_op(exp, false), lp, seq);
                fprintf(out, "\tMOV A, %s\n\tXRL A, %s\n\tJNZ %scasf_%u\n",
                        reg_op(d_old, true), reg_op(exp, true), lp, seq);
                state_reset_all(ctx);
                emit_load_dptr(ctx, p, 0);
                fprintf(out, "\tMOV A, %s\n\tMOVX @DPTR, A\n", reg_op(des, false));
                fprintf(out, "\tINC DPTR\n\tMOV A, %s\n\tMOVX @DPTR, A\n", reg_op(des, true));
            }
            fprintf(out, "\tMOV %s, #1\n\tMOV %s, #0\n\tSJMP %scasd_%u\n",
                    reg_op(d_ok, false), reg_op(d_ok, true), lp, seq);
            fprintf(out, "%scasf_%u:\n", lp, seq);
            fprintf(out, "\tMOV %s, #0\n\tMOV %s, #0\n", reg_op(d_ok, false), reg_op(d_ok, true));
            fprintf(out, "%scasd_%u:\n\tPOP 0xA8\n", lp, seq);
            state_reset_all(ctx);
            return;
        }

        case MI_AVR_JMP:
            emit_jmp_blk(out, ctx, lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            fprintf(out, "\tMOV A, %s\n", reg_op(r, false));
            if (ins->width == 2u) fprintf(out, "\tORL A, %s\n", reg_op(r, true));
            emit_cond_blk(out, ctx,
                          (ins->op == MI_AVR_BR_NZ) ? "JNZ" : "JZ",
                          (ins->op == MI_AVR_BR_NZ) ? "JZ" : "JNZ",
                          lp, mf->fn_index, tb);
            return;
        }

        case MI_AVR_BR_CMP:
            emit_cmp_br(out, ctx, ins->width, ins->ops[0].u.preg, &ins->ops[1],
                        ins->ops[2].u.cond, lp, mf->fn_index,
                        redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_AVR_CALL:
            fputs("\tLCALL ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, i8051_needs_sym_quote);
            fputc('\n', out);
            state_reset_all(ctx);
            return;

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            fprintf(out, "\tMOV DPL, %s\n\tMOV DPH, %s\n\tLCALL __i8051_icall\n",
                    reg_op(fn_r, false), reg_op(fn_r, true));
            state_reset_all(ctx);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (ins->width == 2u) {
                fprintf(out, "\tMOV A, %s\n", reg_op(idx, true));
                emit_cond_blk(out, ctx, "JNZ", "JZ", lp, mf->fn_index, def_b);
            }
            fprintf(out, "\tCLR C\n\tMOV A, %s\n\tSUBB A, #%u\n",
                    reg_op(idx, false), (unsigned)jt->num_entries);
            emit_cond_blk(out, ctx, "JNC", "JC", lp, mf->fn_index, def_b);
            /* A = idx * 3 via B = idx; A = idx + idx + B */
            fprintf(out, "\tMOV A, %s\n\tMOV B, A\n\tADD A, ACC\n\tADD A, B\n", reg_op(idx, false));
            fprintf(out, "\tMOV DPTR, #%sF%u_JT%u\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tJMP @A+DPTR\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\tLJMP %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            state_reset_all(ctx);
            return;
        }

        case MI_AVR_RET:
            fprintf(out, "\tRET\n");
            return;

        case MI_AVR_TRAP:
            /* Undefined MCS-51 opcode 0xA5 -> simulator trap (exit 132). */
            fprintf(out, "\t.byte 0xA5\n");
            return;

        default:
            pir_asm_unexpected_op("i8051", ins->op);
    }
}

/* Tight yet strictly safe upper-bound byte estimate per MIR instruction for short-jump safety. */
static uint32_t i8051_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_PUSH:
        case MI_AVR_POP:         return 4u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_SYM_ADDR:    return 6u;
        case MI_AVR_ZEXT8:       return 6u;
        case MI_AVR_SEXT8:       return 9u;
        case MI_AVR_ICALL:       return 9u;
        case MI_AVR_ADJ_SP:      return 12u;
        case MI_AVR_LD: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 6u : 7u);
        }
        case MI_AVR_ST: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 3u : 7u);
        }
        case MI_AVR_ADD:         return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_SUB:         return (ins->width == 1u) ? 7u : 13u;
        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t uimm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) return (d == a && (uimm == 1u || (uimm & 0xFFu) == 0xFFu)) ? 2u : 6u;
            if (d == a && (uimm == 1u || uimm == 0xFFFFu)) return 8u;
            return 12u;
        }
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint32_t pb = (d == a || d == b) ? 4u : 6u;
            return (ins->width == 1u) ? pb : (pb * 2u);
        }
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return (ins->width == 1u) ? 7u : 9u;
        case MI_AVR_BR_CMP: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0 &&
                (cc == MCOND_LT || cc == MCOND_GE)) return 8u;
            if (ins->width == 1u) return (cc == MCOND_LT || cc == MCOND_GE || cc == MCOND_GT || cc == MCOND_LE) ? 18u : 11u;
            if (cc == MCOND_CC || cc == MCOND_CS || cc == MCOND_HI || cc == MCOND_LS) return 15u;
            if (cc == MCOND_EQ || cc == MCOND_NE) return 18u;
            return 28u;
        }
        case MI_AVR_CMP_SET:     return 34u;
        case MI_AVR_SELECT:      return (ins->aux_id != 0u) ? 20u : 24u;
        case MI_AVR_MUL:         return (ins->width == 1u) ? 8u : 40u;
        case MI_AVR_MUL_WIDE:    return 140u;
        case MI_AVR_ADD32:       return 32u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint8_t w = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (w == 1u) return (ins->op == MI_AVR_SARI) ? 24u : 14u;
            if (s == 0u || s == 8u) return 10u;
            if (s == 1u) return 12u;
            if (s == 7u && ins->op != MI_AVR_SARI) return 12u;
            if (s == 6u && ins->op != MI_AVR_SARI) return 24u;
            if (s == 4u && ins->op != MI_AVR_SARI) return 22u;
            if (s == 5u && ins->op != MI_AVR_SARI) return 34u;
            if (s == 15u) return 18u;
            if (s > 8u) return (ins->op == MI_AVR_SARI) ? 28u : 18u;
            return 40u;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 48u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 28u;
        case MI_AVR_ATOMIC_RMW:  return 68u;
        case MI_AVR_ATOMIC_CAS:  return 80u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 32u + nent * 3u;
        }
        default:                 return 32u;
    }
}

static bool i8051_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    I8051AsmCtx *ctx = (I8051AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_off) abort();
    uint32_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur_off;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur_off += i8051_est_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    blk_off[nb] = cur_off;
    ctx->blk_off = blk_off;

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, i8051_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, i8051_needs_sym_quote);
    fputs(", @function\n", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, i8051_needs_sym_quote);
    fputs(":\n", out);

    PirDwarfLocState dloc;
    memset(&dloc, 0, sizeof(dloc));

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        state_reset_all(ctx);
        if (b > 0u) {
            fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_b = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n == 0u) continue;

        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = n; j-- > 0u; ) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (last_idx == UINT32_MAX) last_idx = j;
            else { prev_idx = j; break; }
        }

        bool invert_br = false;
        bool skip_last_jmp = false;
        uint32_t inv_tgt_blk = UINT32_MAX;
        if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_AVR_JMP) {
            uint32_t f_b = redir_blk(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            if (f_b == next_b) {
                skip_last_jmp = true;
            } else if (prev_idx != UINT32_MAX) {
                MOpcode pop = blk->insts.data[prev_idx].op;
                if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
                    uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
                    uint32_t t_b = redir_blk(ctx, blk->insts.data[prev_idx].ops[t_op_idx].u.block_id);
                    if (t_b == next_b) {
                        invert_br = true;
                        inv_tgt_blk = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dloc, ins->loc_idx);

            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    emit_cmp_br(out, ctx, ins->width, ins->ops[0].u.preg, &ins->ops[1],
                                pir_asm_invert_cond(ins->ops[2].u.cond),
                                lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    MPReg r = ins->ops[0].u.preg;
                    fprintf(out, "\tMOV A, %s\n", reg_op(r, false));
                    if (ins->width == 2u) fprintf(out, "\tORL A, %s\n", reg_op(r, true));
                    emit_cond_blk(out, ctx,
                                  (ins->op == MI_AVR_BR_NZ) ? "JZ" : "JNZ",
                                  (ins->op == MI_AVR_BR_NZ) ? "JNZ" : "JZ",
                                  lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
            }

            /* Fused ADD(w=2) rT, a, b + LD dst, [rT + 0]:
             * - When dst == rT: skip storing rT completely (saves 4 insts, 6 MC, 8B)!
             * - When dst != rT: store rT AND DPL/DPH from A directly (saves 2 MC, 2B)
             *   and keeps DPTR live at (rT, +1) for subsequent stores like a[j+1] = a[j]! */
            if (ins->op == MI_AVR_ADD && ins->width == 2u) {
                uint32_t nj = j + 1u;
                while (nj < n && blk->insts.data[nj].op == MI_NOP) nj++;
                if (nj < n && !(skip_last_jmp && nj == last_idx) &&
                    blk->insts.data[nj].op == MI_AVR_LD) {
                    const MInst *ld = &blk->insts.data[nj];
                    MPReg rT = ins->ops[0].u.preg;
                    MPReg ldst = ld->ops[0].u.preg;
                    if (ld->ops[1].u.preg == rT && (int16_t)ld->ops[2].u.imm == 0) {
                        MPReg a = ins->ops[1].u.preg, b_r = ins->ops[2].u.preg;
                        if (ldst == rT) {
                            fprintf(out, "\tMOV A, %s\n\tADD A, %s\n\tMOV DPL, A\n",
                                    reg_op(a, false), reg_op(b_r, false));
                            fprintf(out, "\tMOV A, %s\n\tADDC A, %s\n\tMOV DPH, A\n",
                                    reg_op(a, true), reg_op(b_r, true));
                        } else {
                            fprintf(out, "\tMOV A, %s\n\tADD A, %s\n\tMOV %s, A\n\tMOV DPL, A\n",
                                    reg_op(a, false), reg_op(b_r, false), reg_op(rT, false));
                            fprintf(out, "\tMOV A, %s\n\tADDC A, %s\n\tMOV %s, A\n\tMOV DPH, A\n",
                                    reg_op(a, true), reg_op(b_r, true), reg_op(rT, true));
                            state_kill_reg(ctx, rT);
                        }
                        if (ld->width == 1u) {
                            fprintf(out, "\tMOVX A, @DPTR\n\tMOV %s, A\n\tMOV %s, #0\n",
                                    reg_op(ldst, false), reg_op(ldst, true));
                            if (ldst != rT) {
                                ctx->dptr_kind = DPTR_REG_DISP;
                                ctx->dptr_base = rT;
                                ctx->dptr_disp = 0;
                            } else {
                                ctx->dptr_kind = DPTR_UNKNOWN;
                            }
                        } else {
                            fprintf(out, "\tMOVX A, @DPTR\n\tMOV %s, A\n\tINC DPTR\n"
                                         "\tMOVX A, @DPTR\n\tMOV %s, A\n",
                                    reg_op(ldst, false), reg_op(ldst, true));
                            if (ldst != rT) {
                                ctx->dptr_kind = DPTR_REG_DISP;
                                ctx->dptr_base = rT;
                                ctx->dptr_disp = 1;
                            } else {
                                ctx->dptr_kind = DPTR_UNKNOWN;
                            }
                        }
                        state_kill_reg(ctx, ldst);
                        j = nj;
                        continue;
                    }
                }
            }

            emit_inst(ctx, mf, ins);
        }
    }

    fputs("\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, i8051_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, i8051_needs_sym_quote);
    fputs("\n\n", out);

    ctx->blk_redir = NULL;
    ctx->blk_off   = NULL;
    free(blk_off);
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_i8051_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    I8051AsmCtx *ctx = (I8051AsmCtx *)calloc(1u, sizeof(I8051AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, i8051_needs_sym_quote, i8051_emit_function);
    ctx->base.header_prefix = "; Generated by pirc (Intel 8051 / MCS-51)\n";
}

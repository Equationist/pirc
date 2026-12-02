/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Microchip PIC18 (PIC18F4520 / PIC18F46K22) Assembly Emitter.
 *
 * Register file (Access Bank 0x00..0x1F — zero bank switching!):
 *   R0L/R0H .. R7L/R7H (0x00..0x0F): 8 allocatable 16-bit GP pairs
 *   T0L/T0H .. T2L/T2H (0x10..0x15): 3 caller-saved regalloc scratch pairs
 *   AT0 .. AT9         (0x16..0x1F): emitter internal scratch bytes
 * Hardware SFRs (Access Bank 0xFD8..0xFFA):
 *   FSR1L/FSR1H : software data stack pointer (SP)
 *   FSR2L/FSR2H : frame pointer (FP, used only when use_fp)
 *   FSR0L/FSR0H : indirect memory pointer (with INDF0/POSTINC0/PLUSW0)
 *   PRODL/PRODH : 1-TCY 8x8->16 hardware multiplier outputs (MULWF/MULLW)
 *   WREG, STATUS (N,OV,Z,DC,C), PCL, PCLATH
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    uint32_t        local_seq;
    bool            use_short_br; /* func safely fits in +/-128-word Bcc range */
    bool            use_bra;      /* func safely fits in +/-1024-word BRA range */
    /* Intra-block FSR0 value tracking: FSR0 == fsr0_base + fsr0_disp. */
    bool            fsr0_valid;
    MPReg           fsr0_base;
    int16_t         fsr0_disp;
} Pic18AsmCtx;

static void fsr0_invalidate_all(Pic18AsmCtx *ctx) {
    ctx->fsr0_valid = false;
}

static void fsr0_invalidate_reg(Pic18AsmCtx *ctx, MPReg r) {
    if (ctx->fsr0_valid && ctx->fsr0_base == r) ctx->fsr0_valid = false;
}

static MCond pic18_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LE: return MCOND_GT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_LS: return MCOND_HI;
        case MCOND_HI: return MCOND_LS;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return cc;
}

static bool pic18_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "W", "F", "WREG", "STATUS", "BSR", "PRODL", "PRODH", "PCL", "PCLATH",
        "FSR0L", "FSR0H", "INDF0", "POSTINC0", "POSTDEC0", "PREINC0", "PLUSW0",
        "FSR1L", "FSR1H", "INDF1", "POSTINC1", "POSTDEC1", "PREINC1", "PLUSW1",
        "FSR2L", "FSR2H", "INDF2", "POSTINC2", "POSTDEC2", "PREINC2", "PLUSW2",
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H",
        "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5", "AT6", "AT7", "AT8", "AT9"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static const char *rlo(MPReg r) {
    static const char *const N[16] = {
        "R0L", "R1L", "R2L", "R3L", "R4L", "R5L", "R6L", "R7L",
        "T0L", "T1L", "T2L", "FSR2L", "FSR1L", "R0L", "R0L", "R0L"
    };
    return N[(uint32_t)r & 15u];
}

static const char *rhi(MPReg r) {
    static const char *const N[16] = {
        "R0H", "R1H", "R2H", "R3H", "R4H", "R5H", "R6H", "R7H",
        "T0H", "T1H", "T2H", "FSR2H", "FSR1H", "R0H", "R0H", "R0H"
    };
    return N[(uint32_t)r & 15u];
}

static uint32_t redir_blk(const Pic18AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_mov_pair(FILE *out, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
    if (w >= 2u) fprintf(out, "\tMOVFF %s, %s\n", rhi(s), rhi(d));
}

static void emit_li_byte(FILE *out, const char *dst, uint8_t v) {
    if (v == 0u) {
        fprintf(out, "\tCLRF %s\n", dst);
    } else if (v == 0xFFu) {
        fprintf(out, "\tSETF %s\n", dst);
    } else {
        fprintf(out, "\tMOVLW %u\n\tMOVWF %s\n", (unsigned)v, dst);
    }
}

static void emit_li_pair(FILE *out, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(out, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u && lo != 0xFFu) {
            fprintf(out, "\tMOVWF %s\n", rhi(d));
        } else {
            emit_li_byte(out, rhi(d), hi);
        }
    }
}

static void emit_addi(FILE *out, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    uint8_t lo = (uint8_t)(k & 0xFFu);
    uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
    if (w == 1u) {
        if (lo == 0u) {
            emit_mov_pair(out, d, s, 1u);
        } else if (lo == 1u) {
            if (d == s) fprintf(out, "\tINCF %s, F\n", rlo(d));
            else        fprintf(out, "\tINCF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
        } else if (lo == 0xFFu) {
            if (d == s) fprintf(out, "\tDECF %s, F\n", rlo(d));
            else        fprintf(out, "\tDECF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
        } else {
            fprintf(out, "\tMOVLW %u\n", (unsigned)lo);
            if (d == s) fprintf(out, "\tADDWF %s, F\n", rlo(d));
            else        fprintf(out, "\tADDWF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
        }
        return;
    }
    if (k == 0u) {
        emit_mov_pair(out, d, s, 2u);
        return;
    }
    if (k == 1u && d == s) {
        fprintf(out, "\tINCF %s, F\n\tBTFSC STATUS, 2\n\tINCF %s, F\n", rlo(d), rhi(d));
        return;
    }
    if (k == 0xFFFFu && d == s) {
        fprintf(out, "\tMOVLW 1\n\tSUBWF %s, F\n\tBTFSS STATUS, 0\n\tDECF %s, F\n", rlo(d), rhi(d));
        return;
    }
    if (lo == 0u) {
        if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
        if (hi == 1u) {
            if (d == s) fprintf(out, "\tINCF %s, F\n", rhi(d));
            else        fprintf(out, "\tINCF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
        } else if (hi == 0xFFu) {
            if (d == s) fprintf(out, "\tDECF %s, F\n", rhi(d));
            else        fprintf(out, "\tDECF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
        } else {
            fprintf(out, "\tMOVLW %u\n", (unsigned)hi);
            if (d == s) fprintf(out, "\tADDWF %s, F\n", rhi(d));
            else        fprintf(out, "\tADDWF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
        }
        return;
    }
    fprintf(out, "\tMOVLW %u\n", (unsigned)lo);
    if (d == s) {
        fprintf(out, "\tADDWF %s, F\n\tMOVLW %u\n\tADDWFC %s, F\n",
                rlo(d), (unsigned)hi, rhi(d));
    } else {
        fprintf(out, "\tADDWF %s, W\n\tMOVWF %s\n\tMOVLW %u\n\tADDWFC %s, W\n\tMOVWF %s\n",
                rlo(s), rlo(d), (unsigned)hi, rhi(s), rhi(d));
    }
}

/* Load FSR0 = base + disp (16-bit). */
static void emit_load_fsr0(FILE *out, Pic18AsmCtx *ctx, MPReg base, int16_t disp) {
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t delta = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (delta == 0) return;
        if (delta == 1) {
            fputs("\tMOVF POSTINC0, W\n", out);
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == -1) {
            fputs("\tMOVF POSTDEC0, W\n", out);
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == 2) {
            fputs("\tMOVF POSTINC0, W\n\tMOVF POSTINC0, W\n", out);
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == -2) {
            fputs("\tMOVF POSTDEC0, W\n\tMOVF POSTDEC0, W\n", out);
            ctx->fsr0_disp = disp;
            return;
        }
    }
    uint16_t d = (uint16_t)disp;
    if (d == 0u) {
        fprintf(out, "\tMOVFF %s, FSR0L\n\tMOVFF %s, FSR0H\n", rlo(base), rhi(base));
    } else {
        uint8_t lo = (uint8_t)(d & 0xFFu);
        uint8_t hi = (uint8_t)((d >> 8u) & 0xFFu);
        if (lo == 0u) {
            fprintf(out, "\tMOVFF %s, FSR0L\n\tMOVLW %u\n\tADDWF %s, W\n\tMOVWF FSR0H\n",
                    rlo(base), (unsigned)hi, rhi(base));
        } else {
            fprintf(out, "\tMOVLW %u\n\tADDWF %s, W\n\tMOVWF FSR0L\n\tMOVLW %u\n\tADDWFC %s, W\n\tMOVWF FSR0H\n",
                    (unsigned)lo, rlo(base), (unsigned)hi, rhi(base));
        }
    }
    ctx->fsr0_valid = true;
    ctx->fsr0_base  = base;
    ctx->fsr0_disp  = disp;
}

static void emit_load(FILE *out, Pic18AsmCtx *ctx, MPReg dst, MPReg base, int16_t disp, uint8_t w) {
    /* Fast path: FSR1 (SP) or FSR2 (FP) with signed 8-bit disp uses INDF/PLUSW! */
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        const char *pw = (base == PIC_SP) ? "PLUSW1" : "PLUSW2";
        const char *indf = (base == PIC_SP) ? "INDF1" : "INDF2";
        if (disp == 0) {
            if (w == 1u) {
                fprintf(out, "\tMOVFF %s, %s\n", indf, rlo(dst));
            } else {
                fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tMOVLW 1\n\tMOVF %s, W\n\tMOVWF %s\n",
                        indf, rlo(dst), pw, rhi(dst));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
        fprintf(out, "\tMOVLW %u\n\tMOVF %s, W\n\tMOVWF %s\n",
                (unsigned)(uint8_t)(int8_t)disp, pw, rlo(dst));
        if (w >= 2u) {
            fprintf(out, "\tMOVLW %u\n\tMOVF %s, W\n\tMOVWF %s\n",
                    (unsigned)(uint8_t)(int8_t)(disp + 1), pw, rhi(dst));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    /* Fast path: if FSR0 already tracks `base`, use PLUSW0 for offsets in [-128..+126]
     * when outside +/-2 of current FSR0 (keeps FSR0 hot across struct/array fields!). */
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            fprintf(out, "\tMOVLW %u\n\tMOVF PLUSW0, W\n\tMOVWF %s\n",
                    (unsigned)(uint8_t)(int8_t)rel, rlo(dst));
            if (w >= 2u) {
                fprintf(out, "\tMOVLW %u\n\tMOVF PLUSW0, W\n\tMOVWF %s\n",
                        (unsigned)(uint8_t)(int8_t)(rel + 1), rhi(dst));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
    }
    emit_load_fsr0(out, ctx, base, disp);
    if (w == 1u) {
        fprintf(out, "\tMOVFF INDF0, %s\n", rlo(dst));
    } else {
        fprintf(out, "\tMOVFF POSTINC0, %s\n\tMOVFF INDF0, %s\n", rlo(dst), rhi(dst));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
    fsr0_invalidate_reg(ctx, dst);
}

static void emit_store(FILE *out, Pic18AsmCtx *ctx, MPReg src, MPReg base, int16_t disp, uint8_t w) {
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        const char *pw = (base == PIC_SP) ? "PLUSW1" : "PLUSW2";
        const char *indf = (base == PIC_SP) ? "INDF1" : "INDF2";
        if (disp == 0) {
            fprintf(out, "\tMOVFF %s, %s\n", rlo(src), indf);
            if (w >= 2u) {
                fprintf(out, "\tMOVLW 1\n\tMOVFF %s, %s\n", rhi(src), pw);
            }
            return;
        }
        fprintf(out, "\tMOVLW %u\n\tMOVFF %s, %s\n",
                (unsigned)(uint8_t)(int8_t)disp, rlo(src), pw);
        if (w >= 2u) {
            fprintf(out, "\tMOVLW %u\n\tMOVFF %s, %s\n",
                    (unsigned)(uint8_t)(int8_t)(disp + 1), rhi(src), pw);
        }
        return;
    }
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            fprintf(out, "\tMOVLW %u\n\tMOVFF %s, PLUSW0\n",
                    (unsigned)(uint8_t)(int8_t)rel, rlo(src));
            if (w >= 2u) {
                fprintf(out, "\tMOVLW %u\n\tMOVFF %s, PLUSW0\n",
                        (unsigned)(uint8_t)(int8_t)(rel + 1), rhi(src));
            }
            return;
        }
    }
    emit_load_fsr0(out, ctx, base, disp);
    if (w == 1u) {
        fprintf(out, "\tMOVFF %s, INDF0\n", rlo(src));
    } else {
        fprintf(out, "\tMOVFF %s, POSTINC0\n\tMOVFF %s, INDF0\n", rlo(src), rhi(src));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
}

/* Emit PIC18 hardware 16x8->16 multiply using 1-TCY MULLW k! */
static void emit_mul_imm8(FILE *out, MPReg d, MPReg a, uint8_t k, uint8_t w) {
    if (w == 1u) {
        fprintf(out, "\tMOVF %s, W\n\tMULLW %u\n\tMOVFF PRODL, %s\n", rlo(a), (unsigned)k, rlo(d));
        return;
    }
    bool alias = (d == a);
    const char *tl = alias ? "AT0" : rlo(d);
    const char *th = alias ? "AT1" : rhi(d);
    fprintf(out, "\tMOVF %s, W\n\tMULLW %u\n\tMOVFF PRODL, %s\n\tMOVFF PRODH, %s\n",
            rlo(a), (unsigned)k, tl, th);
    fprintf(out, "\tMOVF %s, W\n\tMULLW %u\n\tMOVF PRODL, W\n\tADDWF %s, F\n",
            rhi(a), (unsigned)k, th);
    if (alias) {
        fprintf(out, "\tMOVFF AT0, %s\n\tMOVFF AT1, %s\n", rlo(d), rhi(d));
    }
}

/* Emit PIC18 hardware 16x16->16 multiply (just 3 single-cycle MULWF!). */
static void emit_mul(FILE *out, MPReg d, MPReg a, MPReg b, uint8_t w) {
    if (w == 1u) {
        fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVFF PRODL, %s\n", rlo(a), rlo(b), rlo(d));
        return;
    }
    bool alias = (d == a || d == b);
    const char *tl = alias ? "AT0" : rlo(d);
    const char *th = alias ? "AT1" : rhi(d);
    /* MOVFF does NOT clobber WREG, so aL stays in WREG for MULWF bH! */
    fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVFF PRODL, %s\n\tMOVFF PRODH, %s\n",
            rlo(a), rlo(b), tl, th);
    fprintf(out, "\tMULWF %s\n\tMOVF PRODL, W\n\tADDWF %s, F\n", rhi(b), th);
    fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVF PRODL, W\n\tADDWF %s, F\n",
            rhi(a), rlo(b), th);
    if (alias) {
        fprintf(out, "\tMOVFF AT0, %s\n\tMOVFF AT1, %s\n", rlo(d), rhi(d));
    }
}

/* Emit PIC18 hardware 16x16->32 multiply directly into rlo_r/rhi_r when disjoint! */
static void emit_mul_wide_labeled(FILE *out, Pic18AsmCtx *ctx, const char *lp,
                                  MPReg rlo_r, MPReg rhi_r, MPReg a, MPReg b, bool is_signed) {
    bool direct = (rlo_r != a && rlo_r != b && rhi_r != a && rhi_r != b && rlo_r != rhi_r);
    const char *p0 = direct ? rlo(rlo_r) : "AT0";
    const char *p1 = direct ? rhi(rlo_r) : "AT1";
    const char *p2 = direct ? rlo(rhi_r) : "AT2";
    const char *p3 = direct ? rhi(rhi_r) : "AT3";
    /* 1. aL * bL -> p1:p0; WREG keeps aL across MOVFF! */
    fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVFF PRODL, %s\n\tMOVFF PRODH, %s\n",
            rlo(a), rlo(b), p0, p1);
    /* 2. aH * bH -> p3:p2 */
    fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVFF PRODL, %s\n\tMOVFF PRODH, %s\n",
            rhi(a), rhi(b), p2, p3);
    /* 3. aH * bL -> add to p3:p2:p1 (WREG STILL holds aH!) */
    fprintf(out, "\tMULWF %s\n\tMOVF PRODL, W\n\tADDWF %s, F\n"
                 "\tMOVF PRODH, W\n\tADDWFC %s, F\n\tBTFSC STATUS, 0\n\tINCF %s, F\n",
            rlo(b), p1, p2, p3);
    /* 4. aL * bH -> add to p3:p2:p1 */
    fprintf(out, "\tMOVF %s, W\n\tMULWF %s\n\tMOVF PRODL, W\n\tADDWF %s, F\n"
                 "\tMOVF PRODH, W\n\tADDWFC %s, F\n\tBTFSC STATUS, 0\n\tINCF %s, F\n",
            rlo(a), rhi(b), p1, p2, p3);
    if (is_signed) {
        uint32_t s1 = ctx->local_seq++;
        uint32_t s2 = ctx->local_seq++;
        fprintf(out, "\tBTFSS %s, 7\n\tBRA %smw_%u\n", rhi(a), lp, s1);
        fprintf(out, "\tMOVF %s, W\n\tSUBWF %s, F\n\tMOVF %s, W\n\tSUBWFB %s, F\n",
                rlo(b), p2, rhi(b), p3);
        fprintf(out, "%smw_%u:\n", lp, s1);
        fprintf(out, "\tBTFSS %s, 7\n\tBRA %smw_%u\n", rhi(b), lp, s2);
        fprintf(out, "\tMOVF %s, W\n\tSUBWF %s, F\n\tMOVF %s, W\n\tSUBWFB %s, F\n",
                rlo(a), p2, rhi(a), p3);
        fprintf(out, "%smw_%u:\n", lp, s2);
    }
    if (!direct) {
        fprintf(out, "\tMOVFF AT0, %s\n\tMOVFF AT1, %s\n\tMOVFF AT2, %s\n\tMOVFF AT3, %s\n",
                rlo(rlo_r), rhi(rlo_r), rlo(rhi_r), rhi(rhi_r));
    }
}

static void emit_cond_jump(FILE *out, Pic18AsmCtx *ctx, const char *lp,
                           const char *br_if_true, const char *br_if_false,
                           const char *tgt_label, bool short_br, bool use_bra) {
    if (short_br) {
        fprintf(out, "\t%s %s\n", br_if_true, tgt_label);
    } else {
        uint32_t sk = ctx->local_seq++;
        fprintf(out, "\t%s %scmp_%u\n\t%s %s\n%scmp_%u:\n",
                br_if_false, lp, sk, use_bra ? "BRA" : "GOTO", tgt_label, lp, sk);
    }
}

/* Emit branch to `tgt_label` if `lhs <cc> rhs_op` (width = 1 or 2). */
static void emit_br_cmp(FILE *out, Pic18AsmCtx *ctx, const char *lp,
                        MPReg lhs, const MOperand *rhs_op, MCond cc, uint8_t w,
                        const char *tgt_label, bool short_br, bool use_bra) {
    bool is_imm = (rhs_op->kind == MOP_IMM);
    uint16_t imm = is_imm ? (uint16_t)rhs_op->u.imm : 0u;
    MPReg rhs = is_imm ? PIC_R0 : rhs_op->u.preg;
    const char *jmp = use_bra ? "BRA" : "GOTO";
    if (w == 1u) imm &= 0xFFu;

    /* Transform GT/LE/HI/LS into LT/GE/CC/CS. */
    if (is_imm) {
        uint16_t smax = (w == 1u) ? 0x7Fu : 0x7FFFu;
        uint16_t umax = (w == 1u) ? 0xFFu : 0xFFFFu;
        if (cc == MCOND_GT) {
            if (imm == smax) return; /* always false */
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_GE;
        } else if (cc == MCOND_LE) {
            if (imm == smax) { fprintf(out, "\t%s %s\n", jmp, tgt_label); return; }
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_LT;
        } else if (cc == MCOND_HI) {
            if (imm == umax) return;
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_CS;
        } else if (cc == MCOND_LS) {
            if (imm == umax) { fprintf(out, "\t%s %s\n", jmp, tgt_label); return; }
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_CC;
        } else if (cc == MCOND_CC && imm == 0u) {
            return;
        } else if (cc == MCOND_CS && imm == 0u) {
            fprintf(out, "\t%s %s\n", jmp, tgt_label);
            return;
        } else if (cc == MCOND_LT && imm == (w == 1u ? 0x80u : 0x8000u)) {
            return;
        } else if (cc == MCOND_GE && imm == (w == 1u ? 0x80u : 0x8000u)) {
            fprintf(out, "\t%s %s\n", jmp, tgt_label);
            return;
        }
        if (w == 1u) imm &= 0xFFu;
    } else {
        if (cc == MCOND_GT)      { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_LT; }
        else if (cc == MCOND_LE) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_GE; }
        else if (cc == MCOND_HI) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CC; }
        else if (cc == MCOND_LS) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CS; }
    }

    /* Fast sign-bit check for signed compare against 0! */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        const char *msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        fprintf(out, "\t%s %s, 7\n\t%s %s\n",
                (cc == MCOND_LT) ? "BTFSC" : "BTFSS", msb, jmp, tgt_label);
        return;
    }

    /* Fast zero checks for EQ / NE. */
    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) {
            fprintf(out, "\tMOVF %s, F\n", rlo(lhs));
        } else {
            fprintf(out, "\tMOVF %s, W\n\tIORWF %s, W\n", rlo(lhs), rhi(lhs));
        }
        emit_cond_jump(out, ctx, lp,
                       (cc == MCOND_EQ) ? "BZ" : "BNZ",
                       (cc == MCOND_EQ) ? "BNZ" : "BZ",
                       tgt_label, short_br, use_bra);
        return;
    }

    /* General EQ / NE. */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
            fprintf(out, "\tXORWF %s, W\n", rlo(lhs));
            emit_cond_jump(out, ctx, lp,
                           (cc == MCOND_EQ) ? "BZ" : "BNZ",
                           (cc == MCOND_EQ) ? "BNZ" : "BZ",
                           tgt_label, short_br, use_bra);
            return;
        }
        if (cc == MCOND_EQ) {
            uint32_t sk = ctx->local_seq++;
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
            fprintf(out, "\tCPFSEQ %s\n\tBRA %scmp_%u\n", rlo(lhs), lp, sk);
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
            fprintf(out, "\tCPFSEQ %s\n\tBRA %scmp_%u\n\t%s %s\n%scmp_%u:\n",
                    rhi(lhs), lp, sk, jmp, tgt_label, lp, sk);
        } else {
            if (use_bra) {
                if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
                else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
                fprintf(out, "\tCPFSEQ %s\n\tBRA %s\n", rlo(lhs), tgt_label);
                if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
                else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
                fprintf(out, "\tCPFSEQ %s\n\tBRA %s\n", rhi(lhs), tgt_label);
            } else {
                uint32_t sk = ctx->local_seq++;
                uint32_t hit = ctx->local_seq++;
                if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
                else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
                fprintf(out, "\tCPFSEQ %s\n\tBRA %scmp_%u\n", rlo(lhs), lp, hit);
                if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
                else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
                fprintf(out, "\tCPFSEQ %s\n\tBRA %scmp_%u\n\tBRA %scmp_%u\n%scmp_%u:\n\tGOTO %s\n%scmp_%u:\n",
                        rhi(lhs), lp, hit, lp, sk, lp, hit, tgt_label, lp, sk);
            }
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u) and Signed LT (<s) / GE (>=s): compute lhs - rhs. */
    if (w == 1u) {
        if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
        else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
        fprintf(out, "\tSUBWF %s, W\n", rlo(lhs));
    } else {
        if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
        else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
        fprintf(out, "\tSUBWF %s, W\n", rlo(lhs));
        if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
        else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
        fprintf(out, "\tSUBWFB %s, W\n", rhi(lhs));
    }

    if (cc == MCOND_CC) {
        emit_cond_jump(out, ctx, lp, "BNC", "BC", tgt_label, short_br, use_bra);
    } else if (cc == MCOND_CS) {
        emit_cond_jump(out, ctx, lp, "BC", "BNC", tgt_label, short_br, use_bra);
    } else {
        /* Signed: STATUS.N ^ STATUS.OV (W holds high-byte result; flipping bit 7 sets N!). */
        fprintf(out, "\tBTFSC STATUS, 3\n\tXORLW 128\n");
        if (cc == MCOND_LT) {
            emit_cond_jump(out, ctx, lp, "BN", "BNN", tgt_label, short_br, use_bra);
        } else {
            emit_cond_jump(out, ctx, lp, "BNN", "BN", tgt_label, short_br, use_bra);
        }
    }
}

static void emit_shli(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        if (sh == 4u) {
            fprintf(out, "\tSWAPF %s, W\n\tANDLW 240\n\tMOVWF %s\n", rlo(s), rlo(d));
            return;
        }
        if (sh >= 4u) {
            fprintf(out, "\tSWAPF %s, W\n\tANDLW 240\n\tMOVWF %s\n", rlo(s), rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) {
                fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n", rlo(d));
            }
            return;
        }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n", rlo(d));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh >= 12u) {
        fprintf(out, "\tSWAPF %s, W\n\tANDLW 240\n\tMOVWF %s\n\tCLRF %s\n", rlo(s), rhi(d), rlo(d));
        for (uint32_t i = 12u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n", rhi(d));
        }
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVFF %s, %s\n\tCLRF %s\n", rlo(s), rhi(d), rlo(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n", rhi(d));
        }
        return;
    }
    if (sh == 7u) {
        /* x << 7: capture bit 0 of sH into C BEFORE writing dH (safe when d == s!). */
        fprintf(out, "\tRRCF %s, W\n\tMOVFF %s, %s\n\tCLRF %s\n\tRRCF %s, F\n\tRRCF %s, F\n",
                rhi(s), rlo(s), rhi(d), rlo(d), rhi(d), rlo(d));
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n\tRLCF %s, F\n", rlo(d), rhi(d));
    }
}

static void emit_shri(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        if (sh >= 4u) {
            fprintf(out, "\tSWAPF %s, W\n\tANDLW 15\n\tMOVWF %s\n", rlo(s), rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) {
                fprintf(out, "\tBCF STATUS, 0\n\tRRCF %s, F\n", rlo(d));
            }
            return;
        }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRRCF %s, F\n", rlo(d));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh >= 12u) {
        fprintf(out, "\tSWAPF %s, W\n\tANDLW 15\n\tMOVWF %s\n\tCLRF %s\n", rhi(s), rlo(d), rhi(d));
        for (uint32_t i = 12u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRRCF %s, F\n", rlo(d));
        }
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVFF %s, %s\n\tCLRF %s\n", rhi(s), rlo(d), rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            fprintf(out, "\tBCF STATUS, 0\n\tRRCF %s, F\n", rlo(d));
        }
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tBCF STATUS, 0\n\tRRCF %s, F\n\tRRCF %s, F\n", rhi(d), rlo(d));
    }
}

static void emit_sari(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            fprintf(out, "\tRLCF %s, W\n\tRRCF %s, F\n", rlo(d), rlo(d));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh == 15u) {
        fprintf(out, "\tCLRF %s\n\tBTFSC %s, 7\n\tSETF %s\n\tMOVFF %s, %s\n",
                rlo(d), rhi(s), rlo(d), rlo(d), rhi(d));
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVFF %s, %s\n\tCLRF %s\n\tBTFSC %s, 7\n\tSETF %s\n",
                rhi(s), rlo(d), rhi(d), rlo(d), rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            fprintf(out, "\tRLCF %s, W\n\tRRCF %s, F\n", rlo(d), rlo(d));
        }
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tRLCF %s, W\n\tRRCF %s, F\n\tRRCF %s, F\n", rhi(d), rhi(d), rlo(d));
    }
}

static void emit_var_shift(FILE *out, Pic18AsmCtx *ctx, const char *lp,
                           MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint32_t loop = ctx->local_seq++;
    uint32_t done = ctx->local_seq++;
    uint8_t mask = (w == 1u) ? 7u : 15u;
    fprintf(out, "\tMOVF %s, W\n\tANDLW %u\n\tMOVWF AT0\n", rlo(cnt), (unsigned)mask);
    emit_mov_pair(out, d, a, w);
    /* Byte-shift fast path for cnt >= 8 (saves ~45 TCY in rotr32 / variable shifts!). */
    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        uint32_t no8 = ctx->local_seq++;
        fprintf(out, "\tBTFSS AT0, 3\n\tBRA %ssh_%u\n", lp, no8);
        if (op == MI_AVR_SHL) {
            fprintf(out, "\tMOVFF %s, %s\n\tCLRF %s\n", rlo(d), rhi(d), rlo(d));
        } else {
            fprintf(out, "\tMOVFF %s, %s\n\tCLRF %s\n", rhi(d), rlo(d), rhi(d));
        }
        fprintf(out, "\tBCF AT0, 3\n%ssh_%u:\n", lp, no8);
    }
    fprintf(out, "\tMOVF AT0, F\n\tBZ %ssh_%u\n%ssh_%u:\n", lp, done, lp, loop);
    if (op == MI_AVR_SHL) {
        fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, F\n", rlo(d));
        if (w >= 2u) fprintf(out, "\tRLCF %s, F\n", rhi(d));
    } else if (op == MI_AVR_SHR) {
        fprintf(out, "\tBCF STATUS, 0\n");
        if (w >= 2u) fprintf(out, "\tRRCF %s, F\n", rhi(d));
        fprintf(out, "\tRRCF %s, F\n", rlo(d));
    } else {
        const char *top = (w == 1u) ? rlo(d) : rhi(d);
        fprintf(out, "\tRLCF %s, W\n", top);
        if (w >= 2u) fprintf(out, "\tRRCF %s, F\n", rhi(d));
        fprintf(out, "\tRRCF %s, F\n", rlo(d));
    }
    fprintf(out, "\tDECFSZ AT0, F\n\tBRA %ssh_%u\n%ssh_%u:\n", lp, loop, lp, done);
}

static void emit_inst(FILE *out, Pic18AsmCtx *ctx, const PirTargetSpec *target,
                      const MFunc *mf, const MInst *ins, const char *lp) {
    uint32_t fi = mf->fn_index;
    uint8_t w = (ins->width == 1u) ? 1u : 2u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI:
            emit_li_pair(out, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm, w);
            return;

        case MI_AVR_MOV:
        case MI_COPY:
            emit_mov_pair(out, ins->ops[0].u.preg, ins->ops[1].u.preg, w);
            return;

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const MOperand *sym = &ins->ops[1];
            int64_t off = sym->u.sym.offset;
            fputs("\tMOVLW lo(", out);
            pir_asm_emit_sym(out, target, sym->u.sym.name, NULL, pic18_needs_sym_quote);
            if (off > 0)      fprintf(out, " + %" PRId64, off);
            else if (off < 0) fprintf(out, " - %" PRIu64, (uint64_t)0u - (uint64_t)off);
            fprintf(out, ")\n\tMOVWF %s\n", rlo(d));
            fputs("\tMOVLW hi(", out);
            pir_asm_emit_sym(out, target, sym->u.sym.name, NULL, pic18_needs_sym_quote);
            if (off > 0)      fprintf(out, " + %" PRId64, off);
            else if (off < 0) fprintf(out, " - %" PRIu64, (uint64_t)0u - (uint64_t)off);
            fprintf(out, ")\n\tMOVWF %s\n", rhi(d));
            return;
        }

        case MI_AVR_LD:
            emit_load(out, ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_ST:
            emit_store(out, ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            fprintf(out, "\tMOVF POSTDEC1, W\n\tMOVFF %s, POSTDEC1\n\tMOVFF %s, INDF1\n",
                    rhi(r), rlo(r));
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            fprintf(out, "\tMOVFF POSTINC1, %s\n\tMOVFF POSTINC1, %s\n",
                    rlo(r), rhi(r));
            return;
        }

        case MI_AVR_IN_SP:
            emit_mov_pair(out, ins->ops[0].u.preg, PIC_SP, 2u);
            return;

        case MI_AVR_OUT_SP:
            emit_mov_pair(out, PIC_SP, ins->ops[0].u.preg, 2u);
            return;

        case MI_AVR_ADJ_SP:
            emit_addi(out, PIC_SP, PIC_SP, (uint16_t)ins->ops[0].u.imm, 2u);
            return;

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                fprintf(out, "\tMOVF %s, W\n\tADDWF %s, F\n", rlo(b), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tADDWFC %s, F\n", rhi(b), rhi(d));
            } else if (d == b) {
                fprintf(out, "\tMOVF %s, W\n\tADDWF %s, F\n", rlo(a), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tADDWFC %s, F\n", rhi(a), rhi(d));
            } else {
                fprintf(out, "\tMOVF %s, W\n\tADDWF %s, W\n\tMOVWF %s\n", rlo(b), rlo(a), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tADDWFC %s, W\n\tMOVWF %s\n", rhi(b), rhi(a), rhi(d));
            }
            return;
        }

        case MI_AVR_ADDI:
            emit_addi(out, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                fprintf(out, "\tMOVF %s, W\n\tSUBWF %s, F\n", rlo(b), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tSUBWFB %s, F\n", rhi(b), rhi(d));
            } else {
                fprintf(out, "\tMOVF %s, W\n\tSUBWF %s, W\n\tMOVWF %s\n", rlo(b), rlo(a), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tSUBWFB %s, W\n\tMOVWF %s\n", rhi(b), rhi(a), rhi(d));
            }
            return;
        }

        case MI_AVR_MUL:
            if (ins->ops[2].kind == MOP_IMM) {
                emit_mul_imm8(out, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint8_t)ins->ops[2].u.imm, w);
            } else {
                emit_mul(out, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, w);
            }
            return;

        case MI_AVR_MUL_WIDE:
            emit_mul_wide_labeled(out, ctx, lp,
                ins->ops[0].u.preg, ins->ops[1].u.preg,
                ins->ops[2].u.preg, ins->ops[3].u.preg, ins->is_signed);
            return;

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *mn = (ins->op == MI_AVR_AND) ? "ANDWF"
                           : (ins->op == MI_AVR_OR)  ? "IORWF" : "XORWF";
            if (d == a) {
                fprintf(out, "\tMOVF %s, W\n\t%s %s, F\n", rlo(b), mn, rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\t%s %s, F\n", rhi(b), mn, rhi(d));
            } else if (d == b) {
                fprintf(out, "\tMOVF %s, W\n\t%s %s, F\n", rlo(a), mn, rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\t%s %s, F\n", rhi(a), mn, rhi(d));
            } else {
                fprintf(out, "\tMOVF %s, W\n\t%s %s, W\n\tMOVWF %s\n", rlo(b), mn, rlo(a), rlo(d));
                if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\t%s %s, W\n\tMOVWF %s\n", rhi(b), mn, rhi(a), rhi(d));
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t k = (uint16_t)ins->ops[2].u.imm;
            uint8_t lo = (uint8_t)(k & 0xFFu);
            uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
            const char *mn = (ins->op == MI_AVR_ANDI) ? "ANDWF"
                           : (ins->op == MI_AVR_ORI)  ? "IORWF" : "XORWF";
            /* Low byte */
            if (ins->op == MI_AVR_ANDI && lo == 0u) {
                fprintf(out, "\tCLRF %s\n", rlo(d));
            } else if (ins->op == MI_AVR_ANDI && lo == 0xFFu) {
                if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_ORI && lo == 0u) {
                if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_ORI && lo == 0xFFu) {
                fprintf(out, "\tSETF %s\n", rlo(d));
            } else if (ins->op == MI_AVR_XORI && lo == 0u) {
                if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_XORI && lo == 0xFFu) {
                if (d == s) fprintf(out, "\tCOMF %s, F\n", rlo(d));
                else        fprintf(out, "\tCOMF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            } else {
                fprintf(out, "\tMOVLW %u\n", (unsigned)lo);
                if (d == s) fprintf(out, "\t%s %s, F\n", mn, rlo(d));
                else        fprintf(out, "\t%s %s, W\n\tMOVWF %s\n", mn, rlo(s), rlo(d));
            }
            if (w >= 2u) {
                if (ins->op == MI_AVR_ANDI && hi == 0u) {
                    fprintf(out, "\tCLRF %s\n", rhi(d));
                } else if (ins->op == MI_AVR_ANDI && hi == 0xFFu) {
                    if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_ORI && hi == 0u) {
                    if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_ORI && hi == 0xFFu) {
                    fprintf(out, "\tSETF %s\n", rhi(d));
                } else if (ins->op == MI_AVR_XORI && hi == 0u) {
                    if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_XORI && hi == 0xFFu) {
                    if (d == s) fprintf(out, "\tCOMF %s, F\n", rhi(d));
                    else        fprintf(out, "\tCOMF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
                } else {
                    fprintf(out, "\tMOVLW %u\n", (unsigned)hi);
                    if (d == s) fprintf(out, "\t%s %s, F\n", mn, rhi(d));
                    else        fprintf(out, "\t%s %s, W\n\tMOVWF %s\n", mn, rhi(s), rhi(d));
                }
            }
            return;
        }

        case MI_AVR_SHLI:
            emit_shli(out, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHRI:
            emit_shri(out, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SARI:
            emit_sari(out, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
            emit_var_shift(out, ctx, lp, ins->op,
                ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, w);
            return;

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
            fprintf(out, "\tCLRF %s\n", rhi(d));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tMOVFF %s, %s\n", rlo(s), rlo(d));
            fprintf(out, "\tCLRF %s\n\tBTFSC %s, 7\n\tSETF %s\n", rhi(d), rlo(d), rhi(d));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MCond cc = ins->ops[3].u.cond;
            bool rhs_is_imm = (ins->ops[2].kind == MOP_IMM);
            bool disjoint = (d != lhs) && (rhs_is_imm || d != ins->ops[2].u.preg);
            if (disjoint) {
                uint32_t e_lbl = ctx->local_seq++;
                char ebuf[64];
                snprintf(ebuf, sizeof(ebuf), "%scse_%u", lp, e_lbl);
                fprintf(out, "\tCLRF %s\n\tCLRF %s\n", rlo(d), rhi(d));
                emit_br_cmp(out, ctx, lp, lhs, &ins->ops[2], pic18_invert_cond(cc), w, ebuf, true, true);
                fprintf(out, "\tINCF %s, F\n%s:\n", rlo(d), ebuf);
            } else {
                uint32_t t_lbl = ctx->local_seq++;
                uint32_t e_lbl = ctx->local_seq++;
                char tbuf[64];
                snprintf(tbuf, sizeof(tbuf), "%scst_%u", lp, t_lbl);
                emit_br_cmp(out, ctx, lp, lhs, &ins->ops[2], cc, w, tbuf, true, true);
                fprintf(out, "\tCLRF %s\n\tCLRF %s\n\tBRA %scse_%u\n", rlo(d), rhi(d), lp, e_lbl);
                fprintf(out, "%s:\n\tMOVLW 1\n\tMOVWF %s\n\tCLRF %s\n%scse_%u:\n",
                        tbuf, rlo(d), rhi(d), lp, e_lbl);
            }
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            if (tv == fv) {
                emit_mov_pair(out, d, tv, w);
                return;
            }
            if (d == fv) {
                uint32_t e_lbl = ctx->local_seq++;
                fprintf(out, "\tMOVF %s, F\n\tBZ %ssel_%u\n", rlo(cond), lp, e_lbl);
                emit_mov_pair(out, d, tv, w);
                fprintf(out, "%ssel_%u:\n", lp, e_lbl);
                return;
            }
            if (d == tv) {
                uint32_t e_lbl = ctx->local_seq++;
                fprintf(out, "\tMOVF %s, F\n\tBNZ %ssel_%u\n", rlo(cond), lp, e_lbl);
                emit_mov_pair(out, d, fv, w);
                fprintf(out, "%ssel_%u:\n", lp, e_lbl);
                return;
            }
            uint32_t f_lbl = ctx->local_seq++;
            uint32_t e_lbl = ctx->local_seq++;
            fprintf(out, "\tMOVF %s, F\n\tBZ %ssel_%u\n", rlo(cond), lp, f_lbl);
            emit_mov_pair(out, d, tv, w);
            fprintf(out, "\tBRA %ssel_%u\n%ssel_%u:\n", lp, e_lbl, lp, f_lbl);
            emit_mov_pair(out, d, fv, w);
            fprintf(out, "%ssel_%u:\n", lp, e_lbl);
            return;
        }

        case MI_AVR_ATOMIC_LD:
            emit_load(out, ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            return;

        case MI_AVR_ATOMIC_ST:
            emit_store(out, ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            return;

        case MI_AVR_ATOMIC_RMW: {
            fsr0_invalidate_all(ctx);
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            /* Load old value into AT0:AT1. */
            emit_load_fsr0(out, ctx, ptr, 0);
            if (w == 1u) fprintf(out, "\tMOVFF INDF0, AT0\n");
            else         fprintf(out, "\tMOVFF POSTINC0, AT0\n\tMOVFF INDF0, AT1\n");
            /* Compute new value in AT2:AT3. */
            switch (rop) {
                case PIR_RMW_XCHG:
                    fprintf(out, "\tMOVFF %s, AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVFF %s, AT3\n", rhi(val));
                    break;
                case PIR_RMW_ADD:
                    fprintf(out, "\tMOVF %s, W\n\tADDWF AT0, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tADDWFC AT1, W\n\tMOVWF AT3\n", rhi(val));
                    break;
                case PIR_RMW_SUB:
                    fprintf(out, "\tMOVF %s, W\n\tSUBWF AT0, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tSUBWFB AT1, W\n\tMOVWF AT3\n", rhi(val));
                    break;
                case PIR_RMW_AND:
                    fprintf(out, "\tMOVF %s, W\n\tANDWF AT0, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tANDWF AT1, W\n\tMOVWF AT3\n", rhi(val));
                    break;
                case PIR_RMW_OR:
                    fprintf(out, "\tMOVF %s, W\n\tIORWF AT0, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tIORWF AT1, W\n\tMOVWF AT3\n", rhi(val));
                    break;
                case PIR_RMW_XOR:
                    fprintf(out, "\tMOVF %s, W\n\tXORWF AT0, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tXORWF AT1, W\n\tMOVWF AT3\n", rhi(val));
                    break;
                case PIR_RMW_NAND:
                    fprintf(out, "\tMOVF %s, W\n\tANDWF AT0, W\n\tMOVWF AT2\n\tCOMF AT2, F\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tANDWF AT1, W\n\tMOVWF AT3\n\tCOMF AT3, F\n", rhi(val));
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    bool is_s   = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                    bool is_min = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                    uint32_t take_val = ctx->local_seq++;
                    uint32_t done_mm  = ctx->local_seq++;
                    /* Compute AT - val: take val if (is_min ? val < AT : val > AT) == (is_min ? AT > val : AT < val). */
                    fprintf(out, "\tMOVF %s, W\n\tSUBWF AT0, W\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tSUBWFB AT1, W\n", rhi(val));
                    if (is_s) {
                        fprintf(out, "\tBTFSC STATUS, 3\n\tXORLW 128\n");
                        fprintf(out, "\t%s %srmw_%u\n", is_min ? "BNN" : "BN", lp, take_val);
                    } else {
                        fprintf(out, "\t%s %srmw_%u\n", is_min ? "BC" : "BNC", lp, take_val);
                    }
                    fprintf(out, "\tMOVFF AT0, AT2\n");
                    if (w >= 2u) fprintf(out, "\tMOVFF AT1, AT3\n");
                    fprintf(out, "\tBRA %srmw_%u\n%srmw_%u:\n", lp, done_mm, lp, take_val);
                    fprintf(out, "\tMOVFF %s, AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVFF %s, AT3\n", rhi(val));
                    fprintf(out, "%srmw_%u:\n", lp, done_mm);
                    break;
                }
            }
            /* Store AT2:AT3 back to *ptr and return old AT0:AT1 in d. */
            fsr0_invalidate_all(ctx);
            emit_load_fsr0(out, ctx, ptr, 0);
            if (w == 1u) {
                fprintf(out, "\tMOVFF AT2, INDF0\n\tMOVFF AT0, %s\n", rlo(d));
            } else {
                fprintf(out, "\tMOVFF AT2, POSTINC0\n\tMOVFF AT3, INDF0\n"
                             "\tMOVFF AT0, %s\n\tMOVFF AT1, %s\n", rlo(d), rhi(d));
            }
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            fsr0_invalidate_all(ctx);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t neq = ctx->local_seq++;
            uint32_t end = ctx->local_seq++;
            emit_load_fsr0(out, ctx, ptr, 0);
            if (w == 1u) {
                fprintf(out, "\tMOVFF INDF0, %s\n\tCLRF %s\n", rlo(d_old), rhi(d_old));
                fprintf(out, "\tMOVF %s, W\n\tCPFSEQ %s\n\tBRA %scas_%u\n", rlo(exp), rlo(d_old), lp, neq);
                fprintf(out, "\tMOVFF %s, INDF0\n", rlo(des));
            } else {
                fprintf(out, "\tMOVFF POSTINC0, %s\n\tMOVFF INDF0, %s\n", rlo(d_old), rhi(d_old));
                fprintf(out, "\tMOVF %s, W\n\tCPFSEQ %s\n\tBRA %scas_%u\n", rlo(exp), rlo(d_old), lp, neq);
                fprintf(out, "\tMOVF %s, W\n\tCPFSEQ %s\n\tBRA %scas_%u\n", rhi(exp), rhi(d_old), lp, neq);
                fsr0_invalidate_all(ctx);
                emit_load_fsr0(out, ctx, ptr, 0);
                fprintf(out, "\tMOVFF %s, POSTINC0\n\tMOVFF %s, INDF0\n", rlo(des), rhi(des));
            }
            fprintf(out, "\tMOVLW 1\n\tMOVWF %s\n\tCLRF %s\n\tBRA %scas_%u\n", rlo(d_ok), rhi(d_ok), lp, end);
            fprintf(out, "%scas_%u:\n\tCLRF %s\n\tCLRF %s\n%scas_%u:\n",
                    lp, neq, rlo(d_ok), rhi(d_ok), lp, end);
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_JMP:
            fprintf(out, "\t%s %sF%u_B%u\n", ctx->use_bra ? "BRA" : "GOTO",
                    lp, fi, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "%sF%u_B%u", lp, fi, tb);
            if (w == 1u) {
                fprintf(out, "\tMOVF %s, F\n", rlo(r));
            } else {
                fprintf(out, "\tMOVF %s, W\n\tIORWF %s, W\n", rlo(r), rhi(r));
            }
            emit_cond_jump(out, ctx, lp,
                           (ins->op == MI_AVR_BR_NZ) ? "BNZ" : "BZ",
                           (ins->op == MI_AVR_BR_NZ) ? "BZ" : "BNZ",
                           tbuf, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "%sF%u_B%u", lp, fi, redir_blk(ctx, ins->ops[3].u.block_id));
            emit_br_cmp(out, ctx, lp, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond,
                        w, tbuf, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_CALL:
            fputs("\tCALL ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pic18_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_AVR_ICALL: {
            MPReg fn = ins->ops[0].u.preg;
            fprintf(out, "\tMOVFF %s, AT0\n\tMOVFF %s, AT1\n\tCALL _pic18_icall\n",
                    rlo(fn), rhi(fn));
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            uint32_t in_r = ctx->local_seq++;
            /* Bounds check: if idx >= num_entries (unsigned), goto default. */
            fprintf(out, "\tMOVLW %u\n\tSUBWF %s, W\n\tMOVLW %u\n\tSUBWFB %s, W\n\tBNC %ssw_%u\n\tGOTO %sF%u_B%u\n%ssw_%u:\n",
                    (unsigned)(jt->num_entries & 0xFFu), rlo(idx),
                    (unsigned)((jt->num_entries >> 8u) & 0xFFu), rhi(idx),
                    lp, in_r, lp, fi, def_b, lp, in_r);
            /* FSR0 = LJT + (idx << 1) */
            fprintf(out, "\tBCF STATUS, 0\n\tRLCF %s, W\n\tMOVWF AT0\n\tRLCF %s, W\n\tMOVWF AT1\n",
                    rlo(idx), rhi(idx));
            fprintf(out, "\tMOVLW lo(%sJT%u_%u)\n\tADDWF AT0, W\n\tMOVWF FSR0L\n", lp, fi, jtid);
            fprintf(out, "\tMOVLW hi(%sJT%u_%u)\n\tADDWFC AT1, W\n\tMOVWF FSR0H\n", lp, fi, jtid);
            fprintf(out, "\tMOVFF POSTINC0, AT0\n\tMOVFF INDF0, PCLATH\n\tMOVF AT0, W\n\tMOVWF PCL\n");
            return;
        }

        case MI_AVR_RET:
            fputs("\tRETURN\n", out);
            return;

        case MI_AVR_TRAP:
            fputs("\tTRAP\n", out);
            return;

        default:
            fprintf(out, "\t; unhandled MIR op %u\n\tTRAP\n", (unsigned)ins->op);
            return;
    }
}

static bool pic18_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    FILE *out = ((PirAsmBaseCtx *)em->ctx)->out;
    fputs("; Generated by pirc for Microchip PIC18 (pic18-unknown-elf)\n", out);
    fputs("\t.text\n\n", out);
    return true;
}

static uint32_t pic18_est_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_POP:
        case MI_AVR_ZEXT8:
        case MI_AVR_SEXT8:       return 4u;
        case MI_AVR_PUSH:        return 5u;
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:      return 6u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_LD:
        case MI_AVR_ST:
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 12u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 16u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
        case MI_AVR_SWITCH_TBL:  return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 26u;
        case MI_AVR_MUL:         return 32u;
        case MI_AVR_MUL_WIDE:
        case MI_AVR_ATOMIC_RMW:  return 48u;
        case MI_AVR_ATOMIC_CAS:  return 56u;
        default:                 return 16u;
    }
}

static bool pic18_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Pic18AsmCtx *ctx = (Pic18AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section, PIR_GSEG_RODATA, false, false, true);
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, pic18_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic18_needs_sym_quote);
    fputs(", @function\n", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic18_needs_sym_quote);
    fputs(":\n", out);

    uint32_t nb = mf->blocks.len;
    uint32_t *redir = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    if (nb && !redir) abort();
    for (uint32_t b = 0u; b < nb; ++b) redir[b] = b;
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        int32_t only = -1;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (only >= 0) { only = -2; break; }
            only = (int32_t)j;
        }
        if (only >= 0 && blk->insts.data[only].op == MI_AVR_JMP) {
            uint32_t dst = blk->insts.data[only].ops[0].u.block_id;
            if (dst < nb && dst != b) redir[b] = dst;
        }
    }
    /* Break any empty-JMP cycle by pinning one canonical representative per cycle. */
    uint32_t *vis = nb ? (uint32_t *)calloc(nb, sizeof(uint32_t)) : NULL;
    if (nb && !vis) abort();
    for (uint32_t b = 1u; b < nb; ++b) {
        uint32_t cur = b;
        while (redir[cur] != cur) {
            if (vis[cur] == b) {
                redir[cur] = cur;
                break;
            }
            if (vis[cur] != 0u) break;
            vis[cur] = b;
            cur = redir[cur];
        }
    }
    free(vis);
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t cur = redir[b];
        while (redir[cur] != cur) cur = redir[cur];
        redir[b] = cur;
    }
    ctx->blk_redir = redir;

    /* Estimate upper-bound emitted words to choose safe 1-word Bcc (+/-128w) & BRA (+/-1024w). */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && redir[b] != b) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic18_est_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->use_short_br = (total_words <= 116u);
    ctx->use_bra      = (total_words <= 960u);

    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && redir[b] != b) continue;
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        fsr0_invalidate_all(ctx);
        const MBlock *blk = &mf->blocks.data[b];
        /* Find next emitted block for fallthrough JMP elision & branch inversion. */
        uint32_t next_b = b + 1u;
        while (next_b < nb && redir[next_b] != next_b) next_b++;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_AVR_JMP && j + 1u == blk->insts.len &&
                next_b < nb && redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                continue;
            }
            /* Invert conditional branch over fallthrough JMP: saves 2 TCY on every loop/branch! */
            if (j + 2u == blk->insts.len && blk->insts.data[j + 1u].op == MI_AVR_JMP && next_b < nb) {
                uint32_t jmp_tgt = redir_blk(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (ins->op == MI_AVR_BR_CMP && redir_blk(ctx, ins->ops[3].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.ops[2].u.cond     = pic18_invert_cond(ins->ops[2].u.cond);
                    inv.ops[3].u.block_id = jmp_tgt;
                    emit_inst(out, ctx, target, mf, &inv, lp);
                    fsr0_invalidate_all(ctx);
                    j++; /* skip elided JMP */
                    continue;
                }
                if ((ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) &&
                    redir_blk(ctx, ins->ops[1].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.op                = (ins->op == MI_AVR_BR_NZ) ? MI_AVR_BR_Z : MI_AVR_BR_NZ;
                    inv.ops[1].u.block_id = jmp_tgt;
                    emit_inst(out, ctx, target, mf, &inv, lp);
                    fsr0_invalidate_all(ctx);
                    j++; /* skip elided JMP */
                    continue;
                }
            }
            emit_inst(out, ctx, target, mf, ins, lp);
            /* Maintain airtight FSR0 tracking: invalidate if ins modifies fsr0_base or FSR0. */
            if (ins->op == MI_AVR_CALL || ins->op == MI_AVR_ICALL || ins->op == MI_AVR_SWITCH_TBL ||
                ins->op == MI_AVR_JMP || ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z ||
                ins->op == MI_AVR_BR_CMP || ins->op == MI_AVR_RET || ins->op == MI_AVR_TRAP) {
                fsr0_invalidate_all(ctx);
            } else if (ins->op == MI_AVR_PUSH || ins->op == MI_AVR_POP ||
                       ins->op == MI_AVR_OUT_SP || ins->op == MI_AVR_ADJ_SP) {
                fsr0_invalidate_reg(ctx, PIC_SP);
                if (ins->op == MI_AVR_POP && ins->op_count >= 1u) {
                    fsr0_invalidate_reg(ctx, ins->ops[0].u.preg);
                }
            } else if (ins->op != MI_AVR_LD && ins->op != MI_AVR_ST &&
                       ins->op != MI_AVR_ATOMIC_LD && ins->op != MI_AVR_ATOMIC_ST) {
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        fsr0_invalidate_reg(ctx, ins->ops[k].u.preg);
                    }
                }
            }
        }
    }

    fputs("\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic18_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic18_needs_sym_quote);
    fputc('\n', out);

    /* Emit switch jump tables in .rodata (16-bit program word addresses). */
    if (mf->jtables.len > 0u) {
        fputs("\t.section .rodata\n\t.p2align 1\n", out);
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            const MJTable *tab = &mf->jtables.data[jt];
            fprintf(out, "%sJT%u_%u:\n", lp, mf->fn_index, jt);
            for (uint32_t k = 0u; k < tab->num_entries; ++k) {
                fprintf(out, "\t.short %sF%u_B%u\n", lp, mf->fn_index, redir[tab->targets[k]]);
            }
        }
        fputs("\t.text\n", out);
    }

    ctx->blk_redir = NULL;
    free(redir);

    fputc('\n', out);
    return true;
}

static bool pic18_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    PirAsmBaseCtx *base = (PirAsmBaseCtx *)em->ctx;
    pir_asm_emit_globals(base->out, mod, target, pic18_needs_sym_quote);
    return true;
}

static bool pic18_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    free(em->ctx);
    em->ctx = NULL;
    return true;
}

void pir_pic18_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Pic18AsmCtx *ctx = (Pic18AsmCtx *)calloc(1u, sizeof(Pic18AsmCtx));
    if (!ctx) abort();
    ctx->base.out         = out;
    ctx->base.target      = target;
    ctx->base.needs_quote = pic18_needs_sym_quote;
    em->ctx                = ctx;
    em->emit_module_header = pic18_emit_header;
    em->emit_function      = pic18_emit_func;
    em->emit_globals       = pic18_emit_globals;
    em->emit_module_footer = pic18_emit_footer;
}

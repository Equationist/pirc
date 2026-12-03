/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Microchip PIC16 Enhanced Mid-Range (PIC16F18855 / PIC16F1937) Assembly Emitter.
 *
 * Register file (Bank 0 with BSR=0 + Unbanked Common RAM + Core SFRs — zero MOVLB!):
 *   Core SFRs (0x00..0x0A): INDF0, INDF1, PCL, STATUS(Z,DC,C), FSR0L/H, FSR1L/H, BSR, WREG, PCLATH
 *   Bank 0    (0x20..0x31): R0L/H..R7L/H (8 allocatable GP pairs), FPL/H (software FP)
 *   Common    (0x70..0x7F): T0L/H..T2L/H (3 caller-saved scratches), AT0..AT9 (emitter temps)
 *
 * Exploits PIC16F1xxx Enhanced Mid-Range 1-TCY instructions:
 *   MOVIW k[FSR1] / MOVWI k[FSR1] (k in -32..+31)
 *   MOVIW FSR0++  / MOVWI FSR0++  / MOVWI --FSR1 / MOVIW FSR1++
 *   ADDFSR 1, k   (k in -32..+31)
 *   LSLF / LSRF / ASRF / ADDWFC / SUBWFB / CALLW / BRW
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
    bool            use_bra;
    bool            asm_err;
    /* Intra-block FSR0 value tracking: FSR0 == fsr0_base + fsr0_disp. */
    bool            fsr0_valid;
    MPReg           fsr0_base;
    int16_t         fsr0_disp;
} Pic16AsmCtx;

static void fsr0_invalidate_all(Pic16AsmCtx *ctx) {
    ctx->fsr0_valid = false;
}

static void fsr0_invalidate_reg(Pic16AsmCtx *ctx, MPReg r) {
    if (ctx->fsr0_valid && ctx->fsr0_base == r) ctx->fsr0_valid = false;
}

static bool pic16_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "W", "F", "WREG", "STATUS", "BSR", "PCL", "PCLATH", "INTCON",
        "FSR0L", "FSR0H", "INDF0", "FSR1L", "FSR1H", "INDF1", "FSR0", "FSR1",
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H",
        "FPL", "FPH", "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5", "AT6", "AT7", "AT8", "AT9"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static const char *rlo(MPReg r) {
    static const char *const N[16] = {
        "R0L", "R1L", "R2L", "R3L", "R4L", "R5L", "R6L", "R7L",
        "T0L", "T1L", "T2L", "FPL", "FSR1L", "R0L", "R0L", "R0L"
    };
    return N[(uint32_t)r & 15u];
}

static const char *rhi(MPReg r) {
    static const char *const N[16] = {
        "R0H", "R1H", "R2H", "R3H", "R4H", "R5H", "R6H", "R7H",
        "T0H", "T1H", "T2H", "FPH", "FSR1H", "R0H", "R0H", "R0H"
    };
    return N[(uint32_t)r & 15u];
}

static uint32_t redir_blk(const Pic16AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_mov_pair(FILE *out, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
}

static void emit_li_byte(FILE *out, const char *dst, uint8_t v) {
    if (v == 0u) {
        fprintf(out, "\tCLRF %s\n", dst);
    } else {
        fprintf(out, "\tMOVLW %u\n\tMOVWF %s\n", (unsigned)v, dst);
    }
}

static void emit_li_pair(FILE *out, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(out, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u) {
            fprintf(out, "\tMOVWF %s\n", rhi(d));
        } else {
            emit_li_byte(out, rhi(d), hi);
        }
    }
}

static void emit_adj_fsr1(FILE *out, int16_t delta) {
    if (delta == 0) return;
    if (delta >= -32 && delta <= 31) {
        fprintf(out, "\tADDFSR 1, %d\n", (int)delta);
        return;
    }
    if (delta >= -64 && delta <= 62) {
        int16_t half = (delta > 0) ? 31 : -32;
        fprintf(out, "\tADDFSR 1, %d\n\tADDFSR 1, %d\n", (int)half, (int)(delta - half));
        return;
    }
    uint16_t k = (uint16_t)delta;
    fprintf(out, "\tMOVLW %u\n\tADDWF FSR1L, F\n\tMOVLW %u\n\tADDWFC FSR1H, F\n",
            (unsigned)(k & 0xFFu), (unsigned)((k >> 8u) & 0xFFu));
}

static void emit_addi(FILE *out, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    if (d == PIC_SP && s == PIC_SP && w == 2u) {
        emit_adj_fsr1(out, (int16_t)k);
        return;
    }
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
        if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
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

static void emit_load_fsr0(FILE *out, Pic16AsmCtx *ctx, MPReg base, int16_t disp) {
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t delta = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (delta == 0) return;
        if (delta >= -32 && delta <= 31) {
            fprintf(out, "\tADDFSR 0, %d\n", (int)delta);
            ctx->fsr0_disp = disp;
            return;
        }
    }
    uint16_t d = (uint16_t)disp;
    if (d == 0u) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWF FSR0L\n\tMOVF %s, W\n\tMOVWF FSR0H\n",
                rlo(base), rhi(base));
    } else {
        uint8_t lo = (uint8_t)(d & 0xFFu);
        uint8_t hi = (uint8_t)((d >> 8u) & 0xFFu);
        if (lo == 0u) {
            fprintf(out, "\tMOVF %s, W\n\tMOVWF FSR0L\n\tMOVLW %u\n\tADDWF %s, W\n\tMOVWF FSR0H\n",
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

static void emit_load(FILE *out, Pic16AsmCtx *ctx, MPReg dst, MPReg base, int16_t disp, uint8_t w) {
    /* PIC16F1xxx 1-TCY indexed stack access: MOVIW k[FSR1] for k in -32..+31! */
    if (base == PIC_SP && disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        fprintf(out, "\tMOVIW %d[FSR1]\n\tMOVWF %s\n", (int)disp, rlo(dst));
        if (w >= 2u) {
            fprintf(out, "\tMOVIW %d[FSR1]\n\tMOVWF %s\n", (int)(disp + 1), rhi(dst));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    /* Fast path: if FSR0 already tracks `base`, use MOVIW rel[FSR0] directly (0-TCY addr setup)! */
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (rel >= -32 && rel <= (w == 1u ? 31 : 30)) {
            fprintf(out, "\tMOVIW %d[FSR0]\n\tMOVWF %s\n", (int)rel, rlo(dst));
            if (w >= 2u) {
                fprintf(out, "\tMOVIW %d[FSR0]\n\tMOVWF %s\n", (int)(rel + 1), rhi(dst));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
    }
    /* If disp fits in -32..+30, load base into FSR0 (fsr0_disp=0) and use MOVIW disp[FSR0]!
     * Keeps FSR0 = base hot for all subsequent nearby accesses! */
    if (disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit_load_fsr0(out, ctx, base, 0);
        fprintf(out, "\tMOVIW %d[FSR0]\n\tMOVWF %s\n", (int)disp, rlo(dst));
        if (w >= 2u) {
            fprintf(out, "\tMOVIW %d[FSR0]\n\tMOVWF %s\n", (int)(disp + 1), rhi(dst));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    emit_load_fsr0(out, ctx, base, disp);
    if (w == 1u) {
        fprintf(out, "\tMOVF INDF0, W\n\tMOVWF %s\n", rlo(dst));
    } else {
        fprintf(out, "\tMOVIW FSR0++\n\tMOVWF %s\n\tMOVF INDF0, W\n\tMOVWF %s\n",
                rlo(dst), rhi(dst));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
    fsr0_invalidate_reg(ctx, dst);
}

static void emit_store(FILE *out, Pic16AsmCtx *ctx, MPReg src, MPReg base, int16_t disp, uint8_t w) {
    if (base == PIC_SP && disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR1]\n", rlo(src), (int)disp);
        if (w >= 2u) {
            fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR1]\n", rhi(src), (int)(disp + 1));
        }
        return;
    }
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (rel >= -32 && rel <= (w == 1u ? 31 : 30)) {
            fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR0]\n", rlo(src), (int)rel);
            if (w >= 2u) {
                fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR0]\n", rhi(src), (int)(rel + 1));
            }
            return;
        }
    }
    if (disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit_load_fsr0(out, ctx, base, 0);
        fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR0]\n", rlo(src), (int)disp);
        if (w >= 2u) {
            fprintf(out, "\tMOVF %s, W\n\tMOVWI %d[FSR0]\n", rhi(src), (int)(disp + 1));
        }
        return;
    }
    emit_load_fsr0(out, ctx, base, disp);
    if (w == 1u) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWF INDF0\n", rlo(src));
    } else {
        fprintf(out, "\tMOVF %s, W\n\tMOVWI FSR0++\n\tMOVF %s, W\n\tMOVWF INDF0\n",
                rlo(src), rhi(src));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
}

static void emit_tgt_jmp(FILE *out, const char *tgt_label, bool use_bra) {
    if (use_bra) {
        fprintf(out, "\tBRA %s\n", tgt_label);
    } else {
        fprintf(out, "\tMOVLP hi(%s)\n\tGOTO %s\n", tgt_label, tgt_label);
    }
}

/*
 * Emit a conditional branch on bit `b` of file register `reg`:
 *   jump_if_set == true  => jump to `tgt_label` when bit (reg, b) == 1
 *   jump_if_set == false => jump to `tgt_label` when bit (reg, b) == 0
 *
 * Because BTFSC/BTFSS only skips a SINGLE 14-bit word:
 *   - Short (1-word BRA): BTFSC/BTFSS reg, b ; BRA tgt_label
 *   - Long  (2-word MOVLP+GOTO): inverted BTFSS/BTFSC reg, b ; BRA skp ; MOVLP hi(tgt) ; GOTO tgt ; skp:
 */
static void emit_skip_jmp(FILE *out, Pic16AsmCtx *ctx, const char *lp,
                          const char *reg, uint8_t b, bool jump_if_set,
                          const char *tgt_label, bool use_bra) {
    if (use_bra) {
        fprintf(out, "\t%s %s, %u\n\tBRA %s\n",
                jump_if_set ? "BTFSC" : "BTFSS", reg, (unsigned)b, tgt_label);
    } else {
        uint32_t sk = ctx->local_seq++;
        fprintf(out, "\t%s %s, %u\n\tBRA %sskp_%u\n\tMOVLP hi(%s)\n\tGOTO %s\n%sskp_%u:\n",
                jump_if_set ? "BTFSS" : "BTFSC", reg, (unsigned)b,
                lp, sk, tgt_label, tgt_label, lp, sk);
    }
}

static void emit_br_cmp(FILE *out, Pic16AsmCtx *ctx, const char *lp,
                        MPReg lhs, const MOperand *rhs_op, MCond cc, uint8_t w,
                        const char *tgt_label, bool use_bra) {
    bool is_imm = (rhs_op->kind == MOP_IMM);
    uint16_t imm = is_imm ? (uint16_t)rhs_op->u.imm : 0u;
    MPReg rhs = is_imm ? PIC_R0 : rhs_op->u.preg;
    if (w == 1u) imm &= 0xFFu;

    if (is_imm) {
        uint16_t smax = (w == 1u) ? 0x7Fu : 0x7FFFu;
        uint16_t umax = (w == 1u) ? 0xFFu : 0xFFFFu;
        if (cc == MCOND_GT) {
            if (imm == smax) return;
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_GE;
        } else if (cc == MCOND_LE) {
            if (imm == smax) { emit_tgt_jmp(out, tgt_label, use_bra); return; }
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_LT;
        } else if (cc == MCOND_HI) {
            if (imm == umax) return;
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_CS;
        } else if (cc == MCOND_LS) {
            if (imm == umax) { emit_tgt_jmp(out, tgt_label, use_bra); return; }
            imm = (uint16_t)(imm + 1u);
            cc = MCOND_CC;
        } else if (cc == MCOND_CC && imm == 0u) {
            return;
        } else if (cc == MCOND_CS && imm == 0u) {
            emit_tgt_jmp(out, tgt_label, use_bra);
            return;
        } else if (cc == MCOND_LT && imm == (w == 1u ? 0x80u : 0x8000u)) {
            return;
        } else if (cc == MCOND_GE && imm == (w == 1u ? 0x80u : 0x8000u)) {
            emit_tgt_jmp(out, tgt_label, use_bra);
            return;
        }
        if (w == 1u) imm &= 0xFFu;
    } else {
        if (cc == MCOND_GT)      { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_LT; }
        else if (cc == MCOND_LE) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_GE; }
        else if (cc == MCOND_HI) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CC; }
        else if (cc == MCOND_LS) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CS; }
    }

    /* Fast sign-bit check for signed compare against 0. */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        const char *msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        emit_skip_jmp(out, ctx, lp, msb, 7u, cc == MCOND_LT, tgt_label, use_bra);
        return;
    }

    /* Fast zero checks for EQ / NE. */
    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) fprintf(out, "\tMOVF %s, F\n", rlo(lhs));
        else         fprintf(out, "\tMOVF %s, W\n\tIORWF %s, W\n", rlo(lhs), rhi(lhs));
        emit_skip_jmp(out, ctx, lp, "STATUS", 2u, cc == MCOND_EQ, tgt_label, use_bra);
        return;
    }

    /* EQ / NE. */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
            fprintf(out, "\tXORWF %s, W\n", rlo(lhs));
            emit_skip_jmp(out, ctx, lp, "STATUS", 2u, cc == MCOND_EQ, tgt_label, use_bra);
            return;
        }
        if (cc == MCOND_NE) {
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
            fprintf(out, "\tXORWF %s, W\n", rlo(lhs));
            emit_skip_jmp(out, ctx, lp, "STATUS", 2u, false, tgt_label, use_bra);
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
            fprintf(out, "\tXORWF %s, W\n", rhi(lhs));
            emit_skip_jmp(out, ctx, lp, "STATUS", 2u, false, tgt_label, use_bra);
        } else {
            uint32_t sk = ctx->local_seq++;
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
            fprintf(out, "\tXORWF %s, W\n\tBTFSS STATUS, 2\n\tBRA %scmp_%u\n", rlo(lhs), lp, sk);
            if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)((imm >> 8u) & 0xFFu));
            else        fprintf(out, "\tMOVF %s, W\n", rhi(rhs));
            fprintf(out, "\tXORWF %s, W\n", rhi(lhs));
            emit_skip_jmp(out, ctx, lp, "STATUS", 2u, true, tgt_label, use_bra);
            fprintf(out, "%scmp_%u:\n", lp, sk);
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u): compute lhs - rhs, test STATUS.C. */
    if (cc == MCOND_CC || cc == MCOND_CS) {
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
        emit_skip_jmp(out, ctx, lp, "STATUS", 0u, cc == MCOND_CS, tgt_label, use_bra);
        return;
    }

    /* Signed LT (<s) / GE (>=s): compare (lhs ^ sign) - (rhs ^ sign) using unsigned borrow!
     * XORLW 0x80 preserves STATUS.C on PIC16F1xxx! */
    if (w == 1u) {
        fprintf(out, "\tMOVF %s, W\n\tXORLW 128\n\tMOVWF AT1\n", rlo(lhs));
        if (is_imm) {
            fprintf(out, "\tMOVLW %u\n", (unsigned)((imm & 0xFFu) ^ 0x80u));
        } else {
            fprintf(out, "\tMOVF %s, W\n\tXORLW 128\n", rlo(rhs));
        }
        fprintf(out, "\tSUBWF AT1, W\n");
    } else {
        if (is_imm) fprintf(out, "\tMOVLW %u\n", (unsigned)(imm & 0xFFu));
        else        fprintf(out, "\tMOVF %s, W\n", rlo(rhs));
        fprintf(out, "\tSUBWF %s, W\n", rlo(lhs));
        fprintf(out, "\tMOVF %s, W\n\tXORLW 128\n\tMOVWF AT1\n", rhi(lhs));
        if (is_imm) {
            fprintf(out, "\tMOVLW %u\n", (unsigned)(((imm >> 8u) & 0xFFu) ^ 0x80u));
        } else {
            fprintf(out, "\tMOVF %s, W\n\tXORLW 128\n", rhi(rhs));
        }
        fprintf(out, "\tSUBWFB AT1, W\n");
    }
    emit_skip_jmp(out, ctx, lp, "STATUS", 0u, cc == MCOND_GE, tgt_label, use_bra);
}

static void emit_shli(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        if (sh >= 4u) {
            fprintf(out, "\tSWAPF %s, W\n\tANDLW 240\n\tMOVWF %s\n", rlo(s), rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) fprintf(out, "\tLSLF %s, F\n", rlo(d));
            return;
        }
        if (sh == 1u && d != s) {
            fprintf(out, "\tLSLF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            return;
        }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) fprintf(out, "\tLSLF %s, F\n", rlo(d));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh >= 12u) {
        fprintf(out, "\tSWAPF %s, W\n\tANDLW 240\n\tMOVWF %s\n\tCLRF %s\n", rlo(s), rhi(d), rlo(d));
        for (uint32_t i = 12u; i < sh; ++i) fprintf(out, "\tLSLF %s, F\n", rhi(d));
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tCLRF %s\n", rlo(s), rhi(d), rlo(d));
        for (uint32_t i = 8u; i < sh; ++i) fprintf(out, "\tLSLF %s, F\n", rhi(d));
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tLSLF %s, F\n\tRLF %s, F\n", rlo(d), rhi(d));
    }
}

static void emit_shri(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        if (sh >= 4u) {
            fprintf(out, "\tSWAPF %s, W\n\tANDLW 15\n\tMOVWF %s\n", rlo(s), rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) fprintf(out, "\tLSRF %s, F\n", rlo(d));
            return;
        }
        if (sh == 1u && d != s) {
            fprintf(out, "\tLSRF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            return;
        }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) fprintf(out, "\tLSRF %s, F\n", rlo(d));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh >= 12u) {
        fprintf(out, "\tSWAPF %s, W\n\tANDLW 15\n\tMOVWF %s\n\tCLRF %s\n", rhi(s), rlo(d), rhi(d));
        for (uint32_t i = 12u; i < sh; ++i) fprintf(out, "\tLSRF %s, F\n", rlo(d));
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tCLRF %s\n", rhi(s), rlo(d), rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) fprintf(out, "\tLSRF %s, F\n", rlo(d));
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tLSRF %s, F\n\tRRF %s, F\n", rhi(d), rlo(d));
    }
}

static void emit_sari(FILE *out, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(out, d, s, 1u); return; }
        if (sh == 1u && d != s) {
            fprintf(out, "\tASRF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            return;
        }
        emit_mov_pair(out, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) fprintf(out, "\tASRF %s, F\n", rlo(d));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(out, d, s, 2u); return; }
    if (sh == 15u) {
        fprintf(out, "\tMOVLW 0\n\tBTFSC %s, 7\n\tMOVLW 255\n\tMOVWF %s\n\tMOVWF %s\n",
                rhi(s), rlo(d), rhi(d));
        return;
    }
    if (sh >= 8u) {
        fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tMOVLW 0\n\tBTFSC %s, 7\n\tMOVLW 255\n\tMOVWF %s\n",
                rhi(s), rlo(d), rlo(d), rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) fprintf(out, "\tASRF %s, F\n", rlo(d));
        return;
    }
    emit_mov_pair(out, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        fprintf(out, "\tASRF %s, F\n\tRRF %s, F\n", rhi(d), rlo(d));
    }
}

static void emit_var_shift(FILE *out, Pic16AsmCtx *ctx, const char *lp,
                           MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint32_t loop = ctx->local_seq++;
    uint32_t done = ctx->local_seq++;
    uint8_t mask = (w == 1u) ? 7u : 15u;
    fprintf(out, "\tMOVF %s, W\n\tANDLW %u\n\tMOVWF AT0\n", rlo(cnt), (unsigned)mask);
    emit_mov_pair(out, d, a, w);
    /* Byte-shift fast path for cnt >= 8 (saves ~40 TCY in rotr32 / variable shifts!). */
    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        uint32_t no8 = ctx->local_seq++;
        fprintf(out, "\tBTFSS AT0, 3\n\tBRA %ssh_%u\n", lp, no8);
        if (op == MI_AVR_SHL) {
            fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tCLRF %s\n", rlo(d), rhi(d), rlo(d));
        } else {
            fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n\tCLRF %s\n", rhi(d), rlo(d), rhi(d));
        }
        fprintf(out, "\tBCF AT0, 3\n%ssh_%u:\n", lp, no8);
    }
    fprintf(out, "\tMOVF AT0, F\n\tBTFSC STATUS, 2\n\tBRA %ssh_%u\n%ssh_%u:\n", lp, done, lp, loop);
    if (op == MI_AVR_SHL) {
        fprintf(out, "\tLSLF %s, F\n", rlo(d));
        if (w >= 2u) fprintf(out, "\tRLF %s, F\n", rhi(d));
    } else if (op == MI_AVR_SHR) {
        if (w >= 2u) fprintf(out, "\tLSRF %s, F\n\tRRF %s, F\n", rhi(d), rlo(d));
        else         fprintf(out, "\tLSRF %s, F\n", rlo(d));
    } else {
        if (w >= 2u) fprintf(out, "\tASRF %s, F\n\tRRF %s, F\n", rhi(d), rlo(d));
        else         fprintf(out, "\tASRF %s, F\n", rlo(d));
    }
    fprintf(out, "\tDECFSZ AT0, F\n\tBRA %ssh_%u\n%ssh_%u:\n", lp, loop, lp, done);
}

static void emit_inst(FILE *out, Pic16AsmCtx *ctx, const PirTargetSpec *target,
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
            pir_asm_emit_sym(out, target, sym->u.sym.name, NULL, pic16_needs_sym_quote);
            if (off > 0)      fprintf(out, " + %" PRId64, off);
            else if (off < 0) fprintf(out, " - %" PRIu64, (uint64_t)0u - (uint64_t)off);
            fprintf(out, ")\n\tMOVWF %s\n", rlo(d));
            fputs("\tMOVLW hi(", out);
            pir_asm_emit_sym(out, target, sym->u.sym.name, NULL, pic16_needs_sym_quote);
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
            fprintf(out, "\tMOVF %s, W\n\tMOVWI --FSR1\n\tMOVF %s, W\n\tMOVWI --FSR1\n",
                    rhi(r), rlo(r));
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            fprintf(out, "\tMOVIW FSR1++\n\tMOVWF %s\n\tMOVIW FSR1++\n\tMOVWF %s\n",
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
            emit_adj_fsr1(out, (int16_t)ins->ops[0].u.imm);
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
            if (ins->op == MI_AVR_ANDI && lo == 0u) {
                fprintf(out, "\tCLRF %s\n", rlo(d));
            } else if (ins->op == MI_AVR_ANDI && lo == 0xFFu) {
                if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_ORI && lo == 0u) {
                if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_ORI && lo == 0xFFu) {
                fprintf(out, "\tMOVLW 255\n\tMOVWF %s\n", rlo(d));
            } else if (ins->op == MI_AVR_XORI && lo == 0u) {
                if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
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
                    if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_ORI && hi == 0u) {
                    if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_ORI && hi == 0xFFu) {
                    fprintf(out, "\tMOVLW 255\n\tMOVWF %s\n", rhi(d));
                } else if (ins->op == MI_AVR_XORI && hi == 0u) {
                    if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rhi(s), rhi(d));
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
            if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            fprintf(out, "\tCLRF %s\n", rhi(d));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tMOVF %s, W\n\tMOVWF %s\n", rlo(s), rlo(d));
            fprintf(out, "\tMOVLW 0\n\tBTFSC %s, 7\n\tMOVLW 255\n\tMOVWF %s\n", rlo(d), rhi(d));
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
                emit_br_cmp(out, ctx, lp, lhs, &ins->ops[2], pir_asm_invert_cond(cc), w, ebuf, true);
                fprintf(out, "\tINCF %s, F\n%s:\n", rlo(d), ebuf);
            } else {
                uint32_t t_lbl = ctx->local_seq++;
                uint32_t e_lbl = ctx->local_seq++;
                char tbuf[64];
                snprintf(tbuf, sizeof(tbuf), "%scst_%u", lp, t_lbl);
                emit_br_cmp(out, ctx, lp, lhs, &ins->ops[2], cc, w, tbuf, true);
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
                fprintf(out, "\tMOVF %s, F\n\tBTFSC STATUS, 2\n\tBRA %ssel_%u\n", rlo(cond), lp, e_lbl);
                emit_mov_pair(out, d, tv, w);
                fprintf(out, "%ssel_%u:\n", lp, e_lbl);
                return;
            }
            if (d == tv) {
                uint32_t e_lbl = ctx->local_seq++;
                fprintf(out, "\tMOVF %s, F\n\tBTFSS STATUS, 2\n\tBRA %ssel_%u\n", rlo(cond), lp, e_lbl);
                emit_mov_pair(out, d, fv, w);
                fprintf(out, "%ssel_%u:\n", lp, e_lbl);
                return;
            }
            uint32_t f_lbl = ctx->local_seq++;
            uint32_t e_lbl = ctx->local_seq++;
            fprintf(out, "\tMOVF %s, F\n\tBTFSC STATUS, 2\n\tBRA %ssel_%u\n", rlo(cond), lp, f_lbl);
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
            emit_load_fsr0(out, ctx, ptr, 0);
            if (w == 1u) {
                fprintf(out, "\tMOVF INDF0, W\n\tMOVWF AT0\n");
            } else {
                fprintf(out, "\tMOVIW FSR0++\n\tMOVWF AT0\n\tMOVF INDF0, W\n\tMOVWF AT1\n");
            }
            switch (rop) {
                case PIR_RMW_XCHG:
                    fprintf(out, "\tMOVF %s, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tMOVWF AT3\n", rhi(val));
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
                    if (is_s) {
                        if (w == 1u) {
                            fprintf(out, "\tMOVF AT0, W\n\tXORLW 128\n\tMOVWF AT4\n"
                                         "\tMOVF %s, W\n\tXORLW 128\n\tSUBWF AT4, W\n", rlo(val));
                        } else {
                            fprintf(out, "\tMOVF %s, W\n\tSUBWF AT0, W\n"
                                         "\tMOVF AT1, W\n\tXORLW 128\n\tMOVWF AT4\n"
                                         "\tMOVF %s, W\n\tXORLW 128\n\tSUBWFB AT4, W\n",
                                    rlo(val), rhi(val));
                        }
                    } else {
                        fprintf(out, "\tMOVF %s, W\n\tSUBWF AT0, W\n", rlo(val));
                        if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tSUBWFB AT1, W\n", rhi(val));
                    }
                    fprintf(out, "\t%s STATUS, 0\n\tBRA %srmw_%u\n",
                            is_min ? "BTFSC" : "BTFSS", lp, take_val);
                    fprintf(out, "\tMOVF AT0, W\n\tMOVWF AT2\n");
                    if (w >= 2u) fprintf(out, "\tMOVF AT1, W\n\tMOVWF AT3\n");
                    fprintf(out, "\tBRA %srmw_%u\n%srmw_%u:\n", lp, done_mm, lp, take_val);
                    fprintf(out, "\tMOVF %s, W\n\tMOVWF AT2\n", rlo(val));
                    if (w >= 2u) fprintf(out, "\tMOVF %s, W\n\tMOVWF AT3\n", rhi(val));
                    fprintf(out, "%srmw_%u:\n", lp, done_mm);
                    break;
                }
            }
            fsr0_invalidate_all(ctx);
            emit_load_fsr0(out, ctx, ptr, 0);
            if (w == 1u) {
                fprintf(out, "\tMOVF AT2, W\n\tMOVWF INDF0\n\tMOVF AT0, W\n\tMOVWF %s\n", rlo(d));
            } else {
                fprintf(out, "\tMOVF AT2, W\n\tMOVWI FSR0++\n\tMOVF AT3, W\n\tMOVWF INDF0\n"
                             "\tMOVF AT0, W\n\tMOVWF %s\n\tMOVF AT1, W\n\tMOVWF %s\n", rlo(d), rhi(d));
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
                fprintf(out, "\tMOVF INDF0, W\n\tMOVWF %s\n\tCLRF %s\n", rlo(d_old), rhi(d_old));
                fprintf(out, "\tMOVF %s, W\n\tXORWF %s, W\n\tBTFSS STATUS, 2\n\tBRA %scas_%u\n",
                        rlo(exp), rlo(d_old), lp, neq);
                fprintf(out, "\tMOVF %s, W\n\tMOVWF INDF0\n", rlo(des));
            } else {
                fprintf(out, "\tMOVIW FSR0++\n\tMOVWF %s\n\tMOVF INDF0, W\n\tMOVWF %s\n",
                        rlo(d_old), rhi(d_old));
                fprintf(out, "\tMOVF %s, W\n\tXORWF %s, W\n\tBTFSS STATUS, 2\n\tBRA %scas_%u\n",
                        rlo(exp), rlo(d_old), lp, neq);
                fprintf(out, "\tMOVF %s, W\n\tXORWF %s, W\n\tBTFSS STATUS, 2\n\tBRA %scas_%u\n",
                        rhi(exp), rhi(d_old), lp, neq);
                fsr0_invalidate_all(ctx);
                emit_load_fsr0(out, ctx, ptr, 0);
                fprintf(out, "\tMOVF %s, W\n\tMOVWI FSR0++\n\tMOVF %s, W\n\tMOVWF INDF0\n",
                        rlo(des), rhi(des));
            }
            fprintf(out, "\tMOVLW 1\n\tMOVWF %s\n\tCLRF %s\n\tBRA %scas_%u\n", rlo(d_ok), rhi(d_ok), lp, end);
            fprintf(out, "%scas_%u:\n\tCLRF %s\n\tCLRF %s\n%scas_%u:\n",
                    lp, neq, rlo(d_ok), rhi(d_ok), lp, end);
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_JMP: {
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "%sF%u_B%u", lp, fi, redir_blk(ctx, ins->ops[0].u.block_id));
            emit_tgt_jmp(out, tbuf, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "%sF%u_B%u", lp, fi, redir_blk(ctx, ins->ops[1].u.block_id));
            if (w == 1u) fprintf(out, "\tMOVF %s, F\n", rlo(r));
            else         fprintf(out, "\tMOVF %s, W\n\tIORWF %s, W\n", rlo(r), rhi(r));
            emit_skip_jmp(out, ctx, lp, "STATUS", 2u, ins->op == MI_AVR_BR_Z, tbuf, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "%sF%u_B%u", lp, fi, redir_blk(ctx, ins->ops[3].u.block_id));
            emit_br_cmp(out, ctx, lp, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond, w, tbuf,
                        ctx->use_bra);
            return;
        }

        case MI_AVR_CALL:
            fputs("\tMOVLP hi(", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pic16_needs_sym_quote);
            fputs(")\n\tCALL ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pic16_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_AVR_ICALL: {
            /* Native PIC16F1xxx CALLW (2 TCY)! */
            MPReg fn = ins->ops[0].u.preg;
            fprintf(out, "\tMOVF %s, W\n\tMOVWF PCLATH\n\tMOVF %s, W\n\tCALLW\n",
                    rhi(fn), rlo(fn));
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            /* Native PIC16F1xxx BRW inline jump table:
             *   Short mode (use_bra): 1-word BRA entries (index = idxL).
             *   Long mode  (!use_bra, num_entries <= 128): 2-word MOVLP+GOTO entries
             *     indexed by LSLF idxL, W (2 * idxL fits in 0..254). */
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            char def_buf[64];
            snprintf(def_buf, sizeof(def_buf), "%sF%u_B%u", lp, fi, redir_blk(ctx, jt->default_blk));
            fprintf(out, "\tMOVLW %u\n\tSUBWF %s, W\n\tMOVLW %u\n\tSUBWFB %s, W\n",
                    (unsigned)(jt->num_entries & 0xFFu), rlo(idx),
                    (unsigned)((jt->num_entries >> 8u) & 0xFFu), rhi(idx));
            emit_skip_jmp(out, ctx, lp, "STATUS", 0u, true, def_buf, ctx->use_bra);
            if (ctx->use_bra) {
                fprintf(out, "\tMOVF %s, W\n\tBRW\n", rlo(idx));
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(out, "\tBRA %sF%u_B%u\n", lp, fi, redir_blk(ctx, jt->targets[k]));
                }
            } else if (jt->num_entries <= 128u) {
                fprintf(out, "\tLSLF %s, W\n\tBRW\n", rlo(idx));
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    fprintf(out, "\tMOVLP hi(%sF%u_B%u)\n\tGOTO %sF%u_B%u\n",
                            lp, fi, tb, lp, fi, tb);
                }
            } else {
                ctx->asm_err = true;
            }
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

static bool pic16_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    FILE *out = ((PirAsmBaseCtx *)em->ctx)->out;
    fputs("; Generated by pirc for Microchip PIC16 Enhanced Mid-Range (pic16-unknown-elf)\n", out);
    fputs("\t.text\n\n", out);
    return true;
}

static uint32_t pic16_est_inst_words(const MFunc *mf, const MInst *ins) {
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
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ZEXT8:       return 4u;
        case MI_AVR_SEXT8:       return 6u;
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
        case MI_AVR_ATOMIC_ST:   return 10u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 18u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 20u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 16u;
            return 10u + nent;
        }
        case MI_AVR_ATOMIC_RMW:  return 48u;
        case MI_AVR_ATOMIC_CAS:  return 40u;
        default:                 return 16u;
    }
}

static bool pic16_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Pic16AsmCtx *ctx = (Pic16AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section, PIR_GSEG_RODATA, false, false, true);
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, pic16_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic16_needs_sym_quote);
    fputs(", @function\n", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic16_needs_sym_quote);
    fputs(":\n", out);

    uint32_t nb = mf->blocks.len;
    uint32_t *redir = NULL;
    bool     *blk_skip = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &redir, &blk_skip);
    ctx->blk_redir = redir;

    /* Estimate upper-bound emitted words to choose safe 1-word BRA (+/-255w) vs 2-word MOVLP+GOTO. */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic16_est_inst_words(mf, &blk->insts.data[j]);
        }
    }
    ctx->use_bra = (total_words <= 220u);
    ctx->asm_err = false;

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        fsr0_invalidate_all(ctx);
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_AVR_JMP && j + 1u == blk->insts.len &&
                next_b < nb && redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                continue;
            }
            /* Invert conditional branch over fallthrough JMP: saves 2 TCY per loop/branch! */
            if (j + 2u == blk->insts.len && blk->insts.data[j + 1u].op == MI_AVR_JMP && next_b < nb) {
                uint32_t jmp_tgt = redir_blk(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (ins->op == MI_AVR_BR_CMP && redir_blk(ctx, ins->ops[3].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.ops[2].u.cond     = pir_asm_invert_cond(ins->ops[2].u.cond);
                    inv.ops[3].u.block_id = jmp_tgt;
                    emit_inst(out, ctx, target, mf, &inv, lp);
                    fsr0_invalidate_all(ctx);
                    j++;
                    continue;
                }
                if ((ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) &&
                    redir_blk(ctx, ins->ops[1].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.op                = (ins->op == MI_AVR_BR_NZ) ? MI_AVR_BR_Z : MI_AVR_BR_NZ;
                    inv.ops[1].u.block_id = jmp_tgt;
                    emit_inst(out, ctx, target, mf, &inv, lp);
                    fsr0_invalidate_all(ctx);
                    j++;
                    continue;
                }
            }
            emit_inst(out, ctx, target, mf, ins, lp);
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

    ctx->blk_redir = NULL;
    free(blk_skip);
    free(redir);

    fputs("\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic16_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, pic16_needs_sym_quote);
    fputc('\n', out);
    fputc('\n', out);
    return !ctx->asm_err;
}

static bool pic16_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    PirAsmBaseCtx *base = (PirAsmBaseCtx *)em->ctx;
    pir_asm_emit_globals(base->out, mod, target, pic16_needs_sym_quote);
    return true;
}

static bool pic16_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    free(em->ctx);
    em->ctx = NULL;
    return true;
}

void pir_pic16_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Pic16AsmCtx *ctx = (Pic16AsmCtx *)calloc(1u, sizeof(Pic16AsmCtx));
    if (!ctx) abort();
    ctx->base.out         = out;
    ctx->base.target      = target;
    ctx->base.needs_quote = pic16_needs_sym_quote;
    em->ctx                = ctx;
    em->emit_module_header = pic16_emit_header;
    em->emit_function      = pic16_emit_func;
    em->emit_globals       = pic16_emit_globals;
    em->emit_module_footer = pic16_emit_footer;
}

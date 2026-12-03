/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8) ELF Assembly Emitter.
 *
 * Compatible with LLVM-MC (clang --target=sparc-unknown-elf -mcpu=v8) and GNU as.
 *
 * Register discipline:
 *   - %g0 = hardwired zero.
 *   - %g1, %g2, %g3, %g4 = dedicated assembly temporaries NEVER allocated by regalloc.
 *   - %o0..%o5 = caller-saved allocatable; %o6 = %sp; %o7 = call link.
 *   - %l0..%l4, %i0..%i5 = window-saved allocatable; %l5..%l7 = window-saved regalloc scratches.
 *   - %i6 = %fp; %i7 = return link.
 *   - %f0,%f2..%f24 = caller-saved FP pairs; %f26,%f28,%f30 = FP regalloc scratches.
 *   - [%fp - 8] = dedicated 8-byte aligned GP<->FP transfer scratch slot.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    PirConstPool    pool;
    uint32_t        lbl_seq;
} Sparc32AsmCtx;

static uint32_t redir_blk(const Sparc32AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static const char *sparc_fp_br_cc(uint32_t pred) {
    /* Exact SPARCv8 FP branch predicates for PIR_OP_FCMP_OEQ..PIR_OP_FCMP_UGE (0..11):
     * 0:OEQ(fbe) 1:ONE(fblg) 2:OLT(fbl) 3:OLE(fble) 4:OGT(fbg) 5:OGE(fbge)
     * 6:UEQ(fbue) 7:UNE(fbne) 8:ULT(fbul) 9:ULE(fbule) 10:UGT(fbug) 11:UGE(fbuge) */
    static const char *const FBR_CC[12] = {
        "fbe", "fblg", "fbl", "fble", "fbg", "fbge",
        "fbue", "fbne", "fbul", "fbule", "fbug", "fbuge"
    };
    return (pred < 12u) ? FBR_CC[pred] : "fbe";
}

static const char *sparc_reg_name(MPReg r) {
    static const char *const G_N[8] = { "%g0", "%g1", "%g2", "%g3", "%g4", "%g5", "%g6", "%g7" };
    static const char *const O_N[8] = { "%o0", "%o1", "%o2", "%o3", "%o4", "%o5", "%sp", "%o7" };
    static const char *const L_N[8] = { "%l0", "%l1", "%l2", "%l3", "%l4", "%l5", "%l6", "%l7" };
    static const char *const I_N[8] = { "%i0", "%i1", "%i2", "%i3", "%i4", "%i5", "%fp", "%i7" };
    static const char *const F_N[32] = {
        "%f0",  "%f1",  "%f2",  "%f3",  "%f4",  "%f5",  "%f6",  "%f7",
        "%f8",  "%f9",  "%f10", "%f11", "%f12", "%f13", "%f14", "%f15",
        "%f16", "%f17", "%f18", "%f19", "%f20", "%f21", "%f22", "%f23",
        "%f24", "%f25", "%f26", "%f27", "%f28", "%f29", "%f30", "%f31"
    };
    if (r < 8u)  return G_N[r];
    if (r < 16u) return O_N[r - 8u];
    if (r < 24u) return L_N[r - 16u];
    if (r < 32u) return I_N[r - 24u];
    if (r < 64u) return F_N[r - 32u];
    return "%g0";
}

static const char *sparc_fp_lo_name(MPReg r) {
    /* Odd register %f(2k+1) of double pair %f(2k):%f(2k+1). */
    return sparc_reg_name((MPReg)(r + 1u));
}

static bool fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static const char *sparc_cond_cc(MCond cc) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "e",   [MCOND_NE] = "ne",  [MCOND_LT] = "l",   [MCOND_LE] = "le",
        [MCOND_GT] = "g",   [MCOND_GE] = "ge",  [MCOND_CC] = "lu",  [MCOND_LS] = "leu",
        [MCOND_HI] = "gu",  [MCOND_CS] = "geu", [MCOND_MI] = "neg", [MCOND_PL] = "pos",
        [MCOND_VS] = "vs",  [MCOND_VC] = "vc",  [MCOND_P]  = "a",   [MCOND_NP] = "n"
    };
    return ((unsigned)cc < 16u) ? CC[(unsigned)cc] : "e";
}

static inline uint32_t pool_add(PirConstPool *pool, uint8_t width, uint64_t bits) {
    return pir_const_pool_add(pool, bits, width);
}

static void emit_li_reg(FILE *out, const char *dst, uint32_t val) {
    int32_t sv = (int32_t)val;
    if (sv >= -4096 && sv <= 4095) {
        fprintf(out, "\tmov %d, %s\n", (int)sv, dst);
    } else {
        uint32_t hi = val >> 10u;
        uint32_t lo = val & 0x3FFu;
        fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, dst);
        if (lo != 0u) {
            fprintf(out, "\tor %s, %" PRIu32 ", %s\n", dst, lo, dst);
        }
    }
}

/* Compute effective address base + disp into a register (returns base if disp==0, else %g1). */
static const char *emit_addr_g1(FILE *out, MPReg base, int64_t disp, int64_t *out_imm) {
    const char *bn = sparc_reg_name(base);
    if (fits_simm13(disp)) {
        *out_imm = disp;
        return bn;
    }
    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
    fprintf(out, "\tadd %s, %%g1, %%g1\n", bn);
    *out_imm = 0;
    return "%g1";
}

static void emit_inst_sparc32(void *vctx, const MFunc *mf, const MInst *ins) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t func_id = mf->fn_index;
    PirConstPool *pool = &ctx->pool;
    uint32_t *lbl_seq = &ctx->lbl_seq;
    switch ((int)ins->op) {
        case MI_T2_LI:
            emit_li_reg(out, sparc_reg_name(ins->ops[0].u.preg), (uint32_t)ins->ops[1].u.imm);
            break;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(s), sparc_reg_name(d));
            break;
        }

        case MI_T2_SYM_ADDR: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os)) {
                fputs("\tsethi %tle_hix22(", out);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\txor %s, %%tle_lox10(", dn, dn);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\tadd %%g7, %s, %s\n", dn, dn, dn);
                if (off != 0) {
                    if (fits_simm13(off)) fprintf(out, "\tadd %s, %" PRId64 ", %s\n", dn, off, dn);
                    else { emit_li_reg(out, "%g1", (uint32_t)(int32_t)off); fprintf(out, "\tadd %s, %%g1, %s\n", dn, dn); }
                }
            } else {
                fputs("\tsethi %hi(", out);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                if (off != 0) fprintf(out, "%+lld", (long long)off);
                fprintf(out, "), %s\n\tor %s, %%lo(", dn, dn);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                if (off != 0) fprintf(out, "%+lld", (long long)off);
                fprintf(out, "), %s\n", dn);
            }
            break;
        }

        case MI_T2_LD: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width == 2u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 1)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, ins->is_signed ? "ldsb" : "ldub", "%g2", br, imm, false);
                pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + 1, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %s\n", dn);
            } else if (unaligned && ins->width == 4u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 3)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, "ldub", "%g2", br, imm, false);
                pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + 1, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g2\n");
                pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + 2, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g2\n");
                pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + 3, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %s\n", dn);
            } else {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                                                    : "ld";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, mn, dn, br, imm, false);
            }
            break;
        }

        case MI_T2_ST: {
            MPReg sreg = ins->ops[0].u.preg;
            const char *sn = sparc_reg_name(sreg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width == 2u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 1)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                if (sreg == SPARC_G0) {
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g0", br, imm, true);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g0", br, imm + 1, true);
                } else {
                    fprintf(out, "\tsrl %s, 8, %%g2\n", sn);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm, true);
                    pir_asm_sparc_emit_mem_op(out, "stb", sn, br, imm + 1, true);
                }
            } else if (unaligned && ins->width == 4u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 3)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                if (sreg == SPARC_G0) {
                    for (int64_t k = 0; k < 4; ++k) {
                        pir_asm_sparc_emit_mem_op(out, "stb", "%g0", br, imm + k, true);
                    }
                } else {
                    fprintf(out, "\tsrl %s, 24, %%g2\n", sn);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm, true);
                    fprintf(out, "\tsrl %s, 16, %%g2\n", sn);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + 1, true);
                    fprintf(out, "\tsrl %s, 8, %%g2\n", sn);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + 2, true);
                    pir_asm_sparc_emit_mem_op(out, "stb", sn, br, imm + 3, true);
                }
            } else {
                const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "st";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, mn, sn, br, imm, true);
            }
            break;
        }

        case MI_T2_VLD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                /* Byte-by-byte into [%fp-8], then load FP reg(s) from aligned [%fp-8]. */
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g2", br, imm + (int64_t)k, false);
                    fprintf(out, "\tstb %%g2, [%%fp-%u]\n", (unsigned)(8u - k));
                }
                fprintf(out, "\tld [%%fp-8], %s\n", sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tld [%%fp-4], %s\n", sparc_fp_lo_name(d));
            } else if (ins->width == 8u) {
                /* Always use two 32-bit `ld` instructions so 4-byte-aligned f64 never faults! */
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 4)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, "ld", sparc_reg_name(d), br, imm, false);
                pir_asm_sparc_emit_mem_op(out, "ld", sparc_fp_lo_name(d), br, imm + 4, false);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, "ld", sparc_reg_name(d), br, imm, false);
            }
            break;
        }

        case MI_T2_VST: {
            MPReg s = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                fprintf(out, "\tst %s, [%%fp-8]\n", sparc_reg_name(s));
                if (ins->width == 8u) fprintf(out, "\tst %s, [%%fp-4]\n", sparc_fp_lo_name(s));
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    fprintf(out, "\tldub [%%fp-%u], %%g2\n", (unsigned)(8u - k));
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                }
            } else if (ins->width == 8u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 4)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, "st", sparc_reg_name(s), br, imm, true);
                pir_asm_sparc_emit_mem_op(out, "st", sparc_fp_lo_name(s), br, imm + 4, true);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, "st", sparc_reg_name(s), br, imm, true);
            }
            break;
        }

        case MI_T2_PUSH: {
            /* Prologue: save %sp, -frame_sz, %sp */
            int64_t delta = ins->ops[0].u.imm;
            if (fits_simm13(delta)) {
                fprintf(out, "\tsave %%sp, %" PRId64 ", %%sp\n", delta);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)delta);
                fprintf(out, "\tsave %%sp, %%g1, %%sp\n");
            }
            break;
        }

        case MI_T2_ADJ_SP: {
            /* Dynamic alloca: ops[0]=dst, ops[1]=sz, ops[2]=align, aux_id=out_area */
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            uint32_t al = (uint32_t)ins->ops[2].u.imm;
            if (al < 8u) al = 8u;
            uint32_t out_area = ins->aux_id;
            emit_li_reg(out, "%g1", al - 1u);
            fprintf(out, "\tadd %s, %%g1, %%g2\n", sn);
            fprintf(out, "\tandn %%g2, %%g1, %%g2\n");
            if (al > 16u) {
                /* Extra padding so dst = align_up(sp + out_area, al) fits inside allocation. */
                fprintf(out, "\tadd %%g2, %%g1, %%g2\n");
                fprintf(out, "\tandn %%g2, 7, %%g2\n");
            }
            fprintf(out, "\tsub %%sp, %%g2, %%g3\n");
            fprintf(out, "\tandn %%g3, 7, %%sp\n");
            if (fits_simm13((int64_t)out_area)) {
                fprintf(out, "\tadd %%sp, %u, %%g3\n", out_area);
            } else {
                emit_li_reg(out, "%g3", out_area);
                fprintf(out, "\tadd %%sp, %%g3, %%g3\n");
            }
            if (al > 8u) {
                fprintf(out, "\tadd %%g3, %%g1, %%g3\n");
                fprintf(out, "\tandn %%g3, %%g1, %s\n", dn);
            } else {
                fprintf(out, "\tmov %%g3, %s\n", dn);
            }
            break;
        }

        case MI_VA_START: {
            const char *ap = sparc_reg_name(ins->ops[0].u.preg);
            int64_t va_off = ins->ops[1].u.imm;
            if (fits_simm13(va_off)) {
                fprintf(out, "\tadd %%fp, %" PRId64 ", %%g1\n", va_off);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)va_off);
                fprintf(out, "\tadd %%fp, %%g1, %%g1\n");
            }
            fprintf(out, "\tst %%g1, [%s]\n", ap);
            break;
        }

        case MI_T2_ADD:
            fprintf(out, "\tadd %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_ADDI: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (imm == 0) {
                if (ins->ops[0].u.preg != ins->ops[1].u.preg) fprintf(out, "\tmov %s, %s\n", sn, dn);
            } else if (fits_simm13(imm)) {
                fprintf(out, "\tadd %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\tadd %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_SUB: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    fprintf(out, "\tsub %s, %" PRId64 ", %s\n", ln, imm, dn);
                } else {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                    fprintf(out, "\tsub %s, %%g1, %s\n", ln, dn);
                }
            } else {
                fprintf(out, "\tsub %s, %s, %s\n", ln, sparc_reg_name(ins->ops[2].u.preg), dn);
            }
            break;
        }

        case MI_T2_NEG:
            fprintf(out, "\tsub %%g0, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_MUL: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    fprintf(out, "\tsmul %s, %" PRId64 ", %s\n", ln, imm, dn);
                } else {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                    fprintf(out, "\tsmul %s, %%g1, %s\n", ln, dn);
                }
            } else {
                fprintf(out, "\tsmul %s, %s, %s\n", ln, sparc_reg_name(ins->ops[2].u.preg), dn);
            }
            break;
        }

        case MI_T2_MUL_WIDE: {
            const char *dlo = sparc_reg_name(ins->ops[0].u.preg);
            const char *dhi = sparc_reg_name(ins->ops[1].u.preg);
            const char *ln  = sparc_reg_name(ins->ops[2].u.preg);
            const char *rn  = sparc_reg_name(ins->ops[3].u.preg);
            fprintf(out, "\t%s %s, %s, %s\n", ins->is_signed ? "smul" : "umul", ln, rn, dlo);
            fprintf(out, "\trd %%y, %s\n", dhi);
            break;
        }

        case MI_T2_DIV: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            const char *rn = sparc_reg_name(ins->ops[2].u.preg);
            if (ins->is_signed) {
                fprintf(out, "\tsra %s, 31, %%g1\n", ln);
                fprintf(out, "\twr %%g0, %%g1, %%y\n");
                fprintf(out, "\tnop\n\tnop\n\tnop\n");
                fprintf(out, "\tsdiv %s, %s, %s\n", ln, rn, dn);
            } else {
                fprintf(out, "\twr %%g0, %%g0, %%y\n");
                fprintf(out, "\tnop\n\tnop\n\tnop\n");
                fprintf(out, "\tudiv %s, %s, %s\n", ln, rn, dn);
            }
            break;
        }

        case MI_T2_AND:
            fprintf(out, "\tand %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_ANDI: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                fprintf(out, "\tand %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\tand %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_OR:
            fprintf(out, "\tor %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_ORI: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                fprintf(out, "\tor %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\tor %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_XOR:
            fprintf(out, "\txor %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_XORI: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                fprintf(out, "\txor %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\txor %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_SHLI:
            fprintf(out, "\tsll %s, %u, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), (unsigned)(ins->ops[2].u.imm & 31),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_LSRI:
            fprintf(out, "\tsrl %s, %u, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), (unsigned)(ins->ops[2].u.imm & 31),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_ASRI:
            fprintf(out, "\tsra %s, %u, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), (unsigned)(ins->ops[2].u.imm & 31),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_SHL:
            fprintf(out, "\tsll %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_LSR:
            fprintf(out, "\tsrl %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_ASR:
            fprintf(out, "\tsra %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_EXT: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            if (ins->width == 1u) {
                if (ins->is_signed) {
                    fprintf(out, "\tsll %s, 24, %s\n", sn, dn);
                    fprintf(out, "\tsra %s, 24, %s\n", dn, dn);
                } else {
                    fprintf(out, "\tand %s, 255, %s\n", sn, dn);
                }
            } else if (ins->width == 2u) {
                if (ins->is_signed) {
                    fprintf(out, "\tsll %s, 16, %s\n", sn, dn);
                    fprintf(out, "\tsra %s, 16, %s\n", dn, dn);
                } else {
                    fprintf(out, "\tsll %s, 16, %s\n", sn, dn);
                    fprintf(out, "\tsrl %s, 16, %s\n", dn, dn);
                }
            } else if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmov %s, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_CMP_SET: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            const char *rn = sparc_reg_name(ins->ops[2].u.preg);
            MCond cc = ins->ops[3].u.cond;
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, %s\n", ln, rn);
            fprintf(out, "\tb%s .L%u_s%u\n", sparc_cond_cc(cc), func_id, l_done);
            fprintf(out, "\tmov 1, %s\n", dn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_CMPI_SET: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            MCond cc = ins->ops[3].u.cond;
            uint32_t l_done = (*lbl_seq)++;
            if (fits_simm13(imm)) {
                fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, imm);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\tcmp %s, %%g1\n", ln);
            }
            fprintf(out, "\tb%s .L%u_s%u\n", sparc_cond_cc(cc), func_id, l_done);
            fprintf(out, "\tmov 1, %s\n", dn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_SELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            if (tv == fv) {
                if (d != tv) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                break;
            }
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(cond));
            if (d == tv) {
                fprintf(out, "\tbne .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
            } else if (d == fv) {
                fprintf(out, "\tbe .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
            } else {
                fprintf(out, "\tbne .L%u_s%u\n", func_id, l_done);
                fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_CMP_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            const char *dn = sparc_reg_name(d);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            MCond cc  = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            bool tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool fv_imm = (ins->ops[4].kind == MOP_IMM);
            int64_t tv_v = tv_imm ? (int64_t)(int32_t)(uint32_t)ins->ops[3].u.imm : 0;
            int64_t fv_v = fv_imm ? (int64_t)(int32_t)(uint32_t)ins->ops[4].u.imm : 0;
            MPReg tv_r = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg fv_r = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) emit_li_reg(out, dn, (uint32_t)(int32_t)tv_v);
                else if (d != tv_r) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
                break;
            }

            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(cimm)) {
                    fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, cimm);
                } else {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)cimm);
                    fprintf(out, "\tcmp %s, %%g1\n", ln);
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n", ln, sparc_reg_name(ins->ops[2].u.preg));
            }

            uint32_t l_done = (*lbl_seq)++;
            if (!tv_imm && d == tv_r) {
                fprintf(out, "\tb%s .L%u_s%u\n\tnop\n", sparc_cond_cc(cc), func_id, l_done);
                if (fv_imm) emit_li_reg(out, dn, (uint32_t)(int32_t)fv_v);
                else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
            } else if (!fv_imm && d == fv_r) {
                fprintf(out, "\tb%s .L%u_s%u\n\tnop\n", sparc_cond_cc(inv), func_id, l_done);
                if (tv_imm) emit_li_reg(out, dn, (uint32_t)(int32_t)tv_v);
                else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
            } else if (!tv_imm || fits_simm13(tv_v)) {
                fprintf(out, "\tb%s .L%u_s%u\n", sparc_cond_cc(cc), func_id, l_done);
                if (tv_imm) fprintf(out, "\tmov %" PRId64 ", %s\n", tv_v, dn);
                else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
                if (fv_imm) emit_li_reg(out, dn, (uint32_t)(int32_t)fv_v);
                else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
            } else {
                if (fv_imm) emit_li_reg(out, dn, (uint32_t)(int32_t)fv_v);
                else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
                fprintf(out, "\tb%s .L%u_s%u\n\tnop\n", sparc_cond_cc(inv), func_id, l_done);
                emit_li_reg(out, dn, (uint32_t)(int32_t)tv_v);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FSELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            if (tv == fv) {
                if (d != tv) {
                    fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                    if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
                }
                break;
            }
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(cond));
            if (d == tv) {
                fprintf(out, "\tbne .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(fv), sparc_fp_lo_name(d));
            } else if (d == fv) {
                fprintf(out, "\tbe .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
            } else if (ins->width != 8u) {
                fprintf(out, "\tbne .L%u_s%u\n", func_id, l_done);
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
            } else {
                uint32_t l_true = (*lbl_seq)++;
                fprintf(out, "\tbne .L%u_s%u\n", func_id, l_true);
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
                fprintf(out, "\tba .L%u_s%u\n", func_id, l_done);
                fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(fv), sparc_fp_lo_name(d));
                fprintf(out, ".L%u_s%u:\n", func_id, l_true);
                fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(s), sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(s), sparc_fp_lo_name(d));
            }
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t w = (ins->width == 8u) ? 8u : 4u;
            uint32_t cid = pool_add(pool, w, bits);
            fprintf(out, "\tsethi %%hi(.Lfc_%u_%u), %%g1\n", func_id, cid);
            fprintf(out, "\tor %%g1, %%lo(.Lfc_%u_%u), %%g1\n", func_id, cid);
            fprintf(out, "\tld [%%g1], %s\n", sparc_reg_name(d));
            if (w == 8u) fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(d));
            break;
        }

        case MI_T2_VMOV_G2S:
            fprintf(out, "\tst %s, [%%fp-8]\n", sparc_reg_name(ins->ops[1].u.preg));
            fprintf(out, "\tld [%%fp-8], %s\n", sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_VMOV_S2G:
            fprintf(out, "\tst %s, [%%fp-8]\n", sparc_reg_name(ins->ops[1].u.preg));
            fprintf(out, "\tld [%%fp-8], %s\n", sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_VMOV_G2D: {
            MPReg d = ins->ops[0].u.preg;
            fprintf(out, "\tst %s, [%%fp-8]\n", sparc_reg_name(ins->ops[1].u.preg));
            fprintf(out, "\tst %s, [%%fp-4]\n", sparc_reg_name(ins->ops[2].u.preg));
            fprintf(out, "\tld [%%fp-8], %s\n", sparc_reg_name(d));
            fprintf(out, "\tld [%%fp-4], %s\n", sparc_fp_lo_name(d));
            break;
        }

        case MI_T2_VMOV_D2G: {
            MPReg s = ins->ops[2].u.preg;
            fprintf(out, "\tst %s, [%%fp-8]\n", sparc_reg_name(s));
            fprintf(out, "\tst %s, [%%fp-4]\n", sparc_fp_lo_name(s));
            fprintf(out, "\tld [%%fp-8], %s\n", sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tld [%%fp-4], %s\n", sparc_reg_name(ins->ops[1].u.preg));
            break;
        }

        case MI_T2_FADD:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 8u) ? "faddd" : "fadds",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FSUB:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 8u) ? "fsubd" : "fsubs",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FMUL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 8u) ? "fmuld" : "fmuls",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FDIV:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 8u) ? "fdivd" : "fdivs",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FNEG: {
            /* SPARCv8 only has fnegs! For f64, negate high word and copy low word! */
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            fprintf(out, "\tfnegs %s, %s\n", sparc_reg_name(s), sparc_reg_name(d));
            if (ins->width == 8u && d != s) {
                fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(s), sparc_fp_lo_name(d));
            }
            break;
        }

        case MI_T2_FCVT_F2F:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 8u) ? "fstod" : "fdtos",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_I2F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            const char *dn = sparc_reg_name(d);
            const char *sn = sparc_reg_name(s);
            if (ins->is_signed) {
                fprintf(out, "\tst %s, [%%fp-8]\n", sn);
                fprintf(out, "\tld [%%fp-8], %s\n", dn);
                fprintf(out, "\t%s %s, %s\n", (ins->width == 8u) ? "fitod" : "fitos", dn, dn);
            } else {
                /* Unsigned 32-bit -> f64 (via signed fitod + 2^32 if sign bit set), then fdtos if f32! */
                uint32_t l_pos = (*lbl_seq)++;
                uint32_t cid_2p32 = pool_add(pool, 8u, UINT64_C(0x41F0000000000000));
                MPReg tmp = (d == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
                fprintf(out, "\tst %s, [%%fp-8]\n", sn);
                fprintf(out, "\tld [%%fp-8], %s\n", dn);
                fprintf(out, "\tfitod %s, %s\n", dn, dn);
                fprintf(out, "\tcmp %s, 0\n", sn);
                fprintf(out, "\tbge .L%u_s%u\n", func_id, l_pos);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tsethi %%hi(.Lfc_%u_%u), %%g1\n", func_id, cid_2p32);
                fprintf(out, "\tor %%g1, %%lo(.Lfc_%u_%u), %%g1\n", func_id, cid_2p32);
                fprintf(out, "\tld [%%g1], %s\n", sparc_reg_name(tmp));
                fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(tmp));
                fprintf(out, "\tfaddd %s, %s, %s\n", dn, sparc_reg_name(tmp), dn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_pos);
                if (ins->width == 4u) fprintf(out, "\tfdtos %s, %s\n", dn, dn);
            }
            break;
        }

        case MI_T2_FCVT_F2I: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            /* Promote f32 to f64 in scratch pair so all bounds/unsigned logic is uniform & exact. */
            MPReg fv = (s == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
            MPReg bt = (fv == SPARC_F(28u)) ? SPARC_F(26u) : SPARC_F(28u);
            if (bt == s) bt = SPARC_F(26u);
            const char *dn  = sparc_reg_name(d);
            const char *fvn = sparc_reg_name(fv);
            const char *btn = sparc_reg_name(bt);
            uint8_t iw = ins->aux_width ? ins->aux_width : 4u;
            uint32_t mode = ins->aux_id; /* 0=undef, 1=sat, 2=trap */

            if (ins->width == 4u) {
                fprintf(out, "\tfstod %s, %s\n", sparc_reg_name(s), fvn);
            } else {
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(s), fvn);
                fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(s), sparc_fp_lo_name(fv));
            }

            PirFptoiBounds b = pir_isel_fptoi_bounds(ins->is_signed, iw);
            uint32_t sat_lo  = (uint32_t)b.sat_min;
            uint32_t sat_hi  = (uint32_t)b.sat_max;

            uint32_t l_done = (*lbl_seq)++;
            if (mode == 1u || mode == 2u) {
                uint32_t cid_lo = pool_add(pool, 8u, b.lo_f64_bits);
                uint32_t cid_hi = pool_add(pool, 8u, b.hi_f64_bits);

                uint32_t l_nan = (*lbl_seq)++;
                uint32_t l_lo  = (*lbl_seq)++;
                uint32_t l_hi  = (*lbl_seq)++;
                uint32_t l_ok  = (*lbl_seq)++;

                fprintf(out, "\tfcmpd %s, %s\n", fvn, fvn);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tfbu .L%u_s%u\n", func_id, l_nan);
                fprintf(out, "\tnop\n");

                fprintf(out, "\tsethi %%hi(.Lfc_%u_%u), %%g1\n", func_id, cid_lo);
                fprintf(out, "\tor %%g1, %%lo(.Lfc_%u_%u), %%g1\n", func_id, cid_lo);
                fprintf(out, "\tld [%%g1], %s\n", btn);
                fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(bt));
                fprintf(out, "\tfcmpd %s, %s\n", fvn, btn);
                fprintf(out, "\tnop\n");
                fprintf(out, "\t%s .L%u_s%u\n", b.lo_use_lt ? "fbl" : "fble", func_id, l_lo);
                fprintf(out, "\tnop\n");

                fprintf(out, "\tsethi %%hi(.Lfc_%u_%u), %%g1\n", func_id, cid_hi);
                fprintf(out, "\tor %%g1, %%lo(.Lfc_%u_%u), %%g1\n", func_id, cid_hi);
                fprintf(out, "\tld [%%g1], %s\n", btn);
                fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(bt));
                fprintf(out, "\tfcmpd %s, %s\n", fvn, btn);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tfbge .L%u_s%u\n", func_id, l_hi);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tba .L%u_s%u\n", func_id, l_ok);
                fprintf(out, "\tnop\n");

                fprintf(out, ".L%u_s%u:\n", func_id, l_nan);
                if (mode == 2u) {
                    fprintf(out, "\tunimp 0\n");
                } else {
                    fprintf(out, "\tmov 0, %s\n", dn);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_lo);
                if (mode == 2u) {
                    fprintf(out, "\tunimp 0\n");
                } else {
                    emit_li_reg(out, dn, sat_lo);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_hi);
                if (mode == 2u) {
                    fprintf(out, "\tunimp 0\n");
                } else {
                    emit_li_reg(out, dn, sat_hi);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_ok);
            }

            if (ins->is_signed || iw < 4u) {
                fprintf(out, "\tfdtoi %s, %s\n", fvn, fvn);
                fprintf(out, "\tst %s, [%%fp-8]\n", fvn);
                fprintf(out, "\tld [%%fp-8], %s\n", dn);
            } else {
                uint32_t cid_2p31 = pool_add(pool, 8u, UINT64_C(0x41E0000000000000));
                uint32_t l_big = (*lbl_seq)++;
                fprintf(out, "\tsethi %%hi(.Lfc_%u_%u), %%g1\n", func_id, cid_2p31);
                fprintf(out, "\tor %%g1, %%lo(.Lfc_%u_%u), %%g1\n", func_id, cid_2p31);
                fprintf(out, "\tld [%%g1], %s\n", btn);
                fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(bt));
                fprintf(out, "\tfcmpd %s, %s\n", fvn, btn);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tfbge .L%u_s%u\n", func_id, l_big);
                fprintf(out, "\tnop\n");
                fprintf(out, "\tfdtoi %s, %s\n", fvn, fvn);
                fprintf(out, "\tst %s, [%%fp-8]\n", fvn);
                fprintf(out, "\tld [%%fp-8], %s\n", dn);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_big);
                fprintf(out, "\tfsubd %s, %s, %s\n", fvn, btn, fvn);
                fprintf(out, "\tfdtoi %s, %s\n", fvn, fvn);
                fprintf(out, "\tst %s, [%%fp-8]\n", fvn);
                fprintf(out, "\tld [%%fp-8], %s\n", dn);
                fprintf(out, "\tsethi 2097152, %%g1\n"); /* 0x80000000 */
                fprintf(out, "\txor %s, %%g1, %s\n", dn, dn);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FCMP_SET: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *an = sparc_reg_name(ins->ops[1].u.preg);
            const char *bn = sparc_reg_name(ins->ops[2].u.preg);
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "\t%s %s, %s\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s .L%u_s%u\n", sparc_fp_br_cc(ins->aux_id), func_id, l_done);
            fprintf(out, "\tmov 1, %s\n", dn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_DMB:
            fprintf(out, "\tstbar\n");
            break;

        case MI_T2_ATOMIC_LD: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *pn = sparc_reg_name(ins->ops[1].u.preg);
            const char *mn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
            fprintf(out, "\t%s [%s], %s\n", mn, pn, dn);
            fprintf(out, "\tstbar\n");
            break;
        }

        case MI_T2_ATOMIC_ST: {
            const char *vn = sparc_reg_name(ins->ops[0].u.preg);
            const char *pn = sparc_reg_name(ins->ops[1].u.preg);
            const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "st";
            fprintf(out, "\tstbar\n");
            fprintf(out, "\t%s %s, [%s]\n", mn, vn, pn);
            fprintf(out, "\tstbar\n");
            break;
        }

        case MI_T2_ATOMIC_RMW: {
            const char *on = sparc_reg_name(ins->ops[0].u.preg);
            const char *pn = sparc_reg_name(ins->ops[1].u.preg);
            const char *vn = sparc_reg_name(ins->ops[2].u.preg);
            const char *lmn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
            const char *smn = (ins->width == 1u) ? "stb"  : (ins->width == 2u) ? "sth"  : "st";
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            uint32_t l_spin = (*lbl_seq)++;
            fprintf(out, "\tsethi %%hi(__pir_sparc32_lock), %%g1\n");
            fprintf(out, "\tor %%g1, %%lo(__pir_sparc32_lock), %%g1\n");
            fprintf(out, ".L%u_s%u:\n", func_id, l_spin);
            fprintf(out, "\tldstub [%%g1], %%g2\n");
            fprintf(out, "\tcmp %%g2, 0\n");
            fprintf(out, "\tbne .L%u_s%u\n", func_id, l_spin);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s [%s], %%g2\n", lmn, pn);
            switch (rop) {
                case PIR_RMW_XCHG: fprintf(out, "\tmov %s, %%g3\n", vn); break;
                case PIR_RMW_ADD:  fprintf(out, "\tadd %%g2, %s, %%g3\n", vn); break;
                case PIR_RMW_SUB:  fprintf(out, "\tsub %%g2, %s, %%g3\n", vn); break;
                case PIR_RMW_AND:  fprintf(out, "\tand %%g2, %s, %%g3\n", vn); break;
                case PIR_RMW_OR:   fprintf(out, "\tor %%g2, %s, %%g3\n", vn); break;
                case PIR_RMW_XOR:  fprintf(out, "\txor %%g2, %s, %%g3\n", vn); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            fprintf(out, "\t%s %%g3, [%s]\n", smn, pn);
            fprintf(out, "\tstbar\n");
            fprintf(out, "\tstb %%g0, [%%g1]\n");
            fprintf(out, "\tmov %%g2, %s\n", on);
            break;
        }

        case MI_T2_ATOMIC_CAS: {
            const char *on  = sparc_reg_name(ins->ops[0].u.preg);
            const char *okn = sparc_reg_name(ins->ops[1].u.preg);
            const char *pn  = sparc_reg_name(ins->ops[2].u.preg);
            const char *en  = sparc_reg_name(ins->ops[3].u.preg);
            const char *dn  = sparc_reg_name(ins->ops[4].u.preg);
            const char *lmn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
            const char *smn = (ins->width == 1u) ? "stb"  : (ins->width == 2u) ? "sth"  : "st";
            uint32_t l_spin = (*lbl_seq)++;
            uint32_t l_miss = (*lbl_seq)++;
            fprintf(out, "\tsethi %%hi(__pir_sparc32_lock), %%g1\n");
            fprintf(out, "\tor %%g1, %%lo(__pir_sparc32_lock), %%g1\n");
            fprintf(out, ".L%u_s%u:\n", func_id, l_spin);
            fprintf(out, "\tldstub [%%g1], %%g2\n");
            fprintf(out, "\tcmp %%g2, 0\n");
            fprintf(out, "\tbne .L%u_s%u\n", func_id, l_spin);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s [%s], %%g2\n", lmn, pn);
            if (ins->width == 1u) {
                fprintf(out, "\tand %s, 255, %%g3\n", en);
            } else if (ins->width == 2u) {
                fprintf(out, "\tsll %s, 16, %%g3\n", en);
                fprintf(out, "\tsrl %%g3, 16, %%g3\n");
            } else {
                fprintf(out, "\tmov %s, %%g3\n", en);
            }
            fprintf(out, "\tmov 0, %%g4\n");
            fprintf(out, "\tcmp %%g2, %%g3\n");
            fprintf(out, "\tbne .L%u_s%u\n", func_id, l_miss);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s %s, [%s]\n", smn, dn, pn);
            fprintf(out, "\tmov 1, %%g4\n");
            fprintf(out, ".L%u_s%u:\n", func_id, l_miss);
            fprintf(out, "\tstbar\n");
            fprintf(out, "\tstb %%g0, [%%g1]\n");
            fprintf(out, "\tmov %%g2, %s\n", on);
            fprintf(out, "\tmov %%g4, %s\n", okn);
            break;
        }

        case MI_T2_B:
            fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, redir_blk(ctx, ins->ops[0].u.block_id));
            break;

        case MI_T2_BC:
            fprintf(out, "\tcmp %s, %s\n",
                    sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
            fprintf(out, "\tb%s %sBB%u_%u\n\tnop\n",
                    sparc_cond_cc(ins->ops[2].u.cond), lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;

        case MI_T2_BCI: {
            const char *ln = sparc_reg_name(ins->ops[0].u.preg);
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            if (fits_simm13(imm)) {
                fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, imm);
            } else {
                emit_li_reg(out, "%g1", (uint32_t)(int32_t)imm);
                fprintf(out, "\tcmp %s, %%g1\n", ln);
            }
            fprintf(out, "\tb%s %sBB%u_%u\n\tnop\n",
                    sparc_cond_cc(ins->ops[2].u.cond), lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_FBC: {
            const char *an = sparc_reg_name(ins->ops[0].u.preg);
            const char *bn = sparc_reg_name(ins->ops[1].u.preg);
            /* CRITICAL SPARCv8: 1 nop required after fcmps/fcmpd before fb<cc>! */
            fprintf(out, "\t%s %s, %s\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s %sBB%u_%u\n\tnop\n",
                    sparc_fp_br_cc(ins->aux_id), lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_BR_NZ:
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tbne %sBB%u_%u\n\tnop\n", lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tbe %sBB%u_%u\n\tnop\n", lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_CALL:
            fputs("\tcall ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
            fputs("\n\tnop\n", out);
            if (ins->aux_id > 0u) {
                fprintf(out, "\tunimp %u\n", (unsigned)(ins->aux_id - 1u));
            }
            break;

        case MI_T2_CALL_IND:
            fprintf(out, "\tcall %s\n\tnop\n", sparc_reg_name(ins->ops[0].u.preg));
            if (ins->aux_id > 0u) {
                fprintf(out, "\tunimp %u\n", (unsigned)(ins->aux_id - 1u));
            }
            break;

        case MI_T2_SWITCH_TBL: {
            const char *idx = sparc_reg_name(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            fprintf(out, "\tsethi %%hi(.Ljt_%u_%u), %%g1\n", func_id, jtid);
            fprintf(out, "\tor %%g1, %%lo(.Ljt_%u_%u), %%g1\n", func_id, jtid);
            fprintf(out, "\tsll %s, 2, %%g2\n", idx);
            fprintf(out, "\tld [%%g1+%%g2], %%g1\n");
            fprintf(out, "\tjmp %%g1\n\tnop\n");
            break;
        }

        case MI_T2_RET: {
            const char *ret_mn = (ins->aux_id == 1u) ? "jmp %i7+12" : "ret";
            if (ins->op_count == 3u) {
                const char *rd  = sparc_reg_name(ins->ops[0].u.preg);
                const char *rs1 = sparc_reg_name(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    fprintf(out, "\t%s\n\trestore %s, %" PRId64 ", %s\n",
                            ret_mn, rs1, ins->ops[2].u.imm, rd);
                } else {
                    fprintf(out, "\t%s\n\trestore %s, %s, %s\n",
                            ret_mn, rs1, sparc_reg_name(ins->ops[2].u.preg), rd);
                }
            } else {
                fprintf(out, "\t%s\n\trestore\n", ret_mn);
            }
            break;
        }

        case MI_T2_TRAP:
            fprintf(out, "\tunimp 0\n");
            break;

        case MI_NOP:
            break;

        default:
            pir_asm_unexpected_op("sparc32", ins->op);
    }
}

static uint64_t sparc32_asm_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static void sparc32_asm_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u && ins->width == 4u) w = 8u;
            if ((ins->op == MI_T2_VMOV_G2D || ins->op == MI_T2_VMOV_D2G) && ins->ops[k].u.preg >= 32u) {
                w = 8u;
            }
            uint64_t bits = sparc32_asm_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    switch ((unsigned)ins->op) {
        case MI_T2_DIV: case MI_T2_MUL_WIDE: case MI_T2_ADJ_SP:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL:
        case MI_T2_LOAD_IMM_FP:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            /* Clobbers %g1..%g4 and regalloc scratch FP pairs %f26..%f31. */
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(0x3F) << 58u);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool sparc32_asm_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_DMB: case MI_VA_START:
            return true;
        default:
            return false;
    }
}

static bool sparc32_asm_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B: case MI_T2_BC: case MI_T2_BCI:
        case MI_T2_FBC: case MI_T2_BR_Z: case MI_T2_BR_NZ:
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_RET:
        case MI_T2_TRAP: case MI_T2_PUSH: case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: case MI_T2_FCMP_SET:
        case MI_T2_SELECT: case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV: case MI_T2_MUL_WIDE:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

/* Returns true iff `ins` emits EXACTLY 1 SPARCv8 instruction and does NOT modify %icc or %g1..%g4. */
static bool sparc32_is_single_ds_insn(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_LI: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) return false;
            uint32_t u = (uint32_t)ins->ops[1].u.imm;
            int32_t sv = (int32_t)u;
            return (sv >= -4096 && sv <= 4095) || ((u & 0x3FFu) == 0u);
        }
        case MI_T2_ADD: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: case MI_T2_NEG:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            return true;
        case MI_T2_ADDI: {
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (imm == 0) {
                return ins->ops[0].u.preg != ins->ops[1].u.preg;
            }
            return fits_simm13(imm);
        }
        case MI_T2_SUB:
        case MI_T2_MUL:
            if (ins->ops[2].kind == MOP_IMM) {
                return fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
            }
            return true;
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
            return fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
        case MI_T2_EXT:
            return (ins->width == 1u && !ins->is_signed);
        case MI_T2_LD:
        case MI_T2_ST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FCVT_F2F:
            return true;
        default:
            return false;
    }
}

static bool sparc32_is_idx_load_pair(const MInst *a, const MInst *ld) {
    if (a->op != MI_T2_ADD || ld->op != MI_T2_LD) return false;
    if (a->op_count < 3u || ld->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_PREG) return false;
    if (ld->ops[0].kind != MOP_PREG || ld->ops[1].kind != MOP_PREG || ld->ops[2].kind != MOP_IMM) return false;
    bool unaligned = (ld->aux_width > 0u && ld->aux_width < ld->width);
    if (unaligned || ld->ops[2].u.imm != 0) return false;
    MPReg tmp = a->ops[0].u.preg;
    if (tmp == SPARC_G0) return false;
    return ld->ops[0].u.preg == tmp && ld->ops[1].u.preg == tmp;
}

static void sparc32_emit_blocks_opt(Sparc32AsmCtx *ctx, const PirModule *mod,
                                    const MFunc *mf, const uint32_t *blk_redir,
                                    const bool *blk_skip) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t func_id = mf->fn_index;
    uint32_t nb = mf->blocks.len;
    PirDwarfLocState loc_st = {0};

    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        const MBlock *mb = &mf->blocks.data[b];
        if (b > 0u) {
            fprintf(out, "%sBB%u_%u:\n", lp, func_id, b);
        }
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip[next_live]) next_live++;

        uint32_t n = mb->insts.len;
        if (n == 0u) continue;

        /* Pre-scan: indexed load pairs and branch/call delay-slot fillings. */
        int32_t *ds_idx      = (int32_t *)malloc((size_t)n * sizeof(int32_t));
        uint8_t *ds_consumed = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_ld_src  = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_ld_dst  = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        if (!ds_idx || !ds_consumed || !idx_ld_src || !idx_ld_dst) abort();
        for (uint32_t j = 0u; j < n; ++j) ds_idx[j] = -1;

        for (uint32_t j = 0u; j + 1u < n; ++j) {
            if (sparc32_is_idx_load_pair(&mb->insts.data[j], &mb->insts.data[j + 1u])) {
                idx_ld_src[j]      = 1u;
                idx_ld_dst[j + 1u] = 1u;
                j++;
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue; /* Fallthrough elided */
            }
            bool is_br = (ins->op == MI_T2_B || ins->op == MI_T2_BC ||
                          ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
                          (ins->op == MI_T2_BCI &&
                           fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm)));
            bool is_cl = ((ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) && ins->aux_id == 0u);
            if (!is_br && !is_cl) continue;

            uint64_t br_rd = 0u, br_wr = 0u;
            sparc32_asm_rw_masks(ins, &br_rd, &br_wr);
            if (is_cl) {
                br_rd |= (UINT64_C(1) << SPARC_O7);
                br_wr |= (UINT64_C(1) << SPARC_O7);
            }

            /* Search backward up to 3 slots for a valid independent single-insn delay-slot filler. */
            for (uint32_t dist = 1u; dist <= 3u && j >= dist; ++dist) {
                uint32_t ci = j - dist;
                if (ds_consumed[ci] || idx_ld_src[ci] || idx_ld_dst[ci]) continue;
                const MInst *cand = &mb->insts.data[ci];
                if (cand->op == MI_NOP) continue;
                if (sparc32_asm_is_barrier(cand)) break;
                if (!sparc32_is_single_ds_insn(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                sparc32_asm_rw_masks(cand, &crd, &cwr);
                if ((cwr & (UINT64_C(1) << SPARC_SP)) != 0u) continue;
                if ((cwr & (UINT64_C(1) << SPARC_I(6u))) != 0u) continue;
                if ((cwr & (UINT64_C(0xF) << 1u)) != 0u) continue;
                if ((cwr & br_rd) != 0u) continue;
                if (is_cl && ((crd & (UINT64_C(1) << SPARC_O7)) != 0u ||
                              (cwr & (UINT64_C(1) << SPARC_O7)) != 0u)) continue;

                bool ok = true;
                bool cand_mem = sparc32_asm_is_mem_op(cand);
                for (uint32_t m = ci + 1u; m < j; ++m) {
                    if (ds_consumed[m]) continue;
                    const MInst *mid = &mb->insts.data[m];
                    if (mid->op == MI_NOP) continue;
                    if (sparc32_asm_is_barrier(mid)) { ok = false; break; }
                    if (cand_mem && sparc32_asm_is_mem_op(mid)) { ok = false; break; }
                    uint64_t mrd = 0u, mwr = 0u;
                    sparc32_asm_rw_masks(mid, &mrd, &mwr);
                    if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) {
                        ok = false; break;
                    }
                }
                if (ok) {
                    ds_idx[j] = (int32_t)ci;
                    ds_consumed[ci] = 1u;
                    break;
                }
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            if (ds_consumed[j] || idx_ld_src[j]) continue;
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            if (idx_ld_dst[j]) {
                const MInst *add = &mb->insts.data[j - 1u];
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                                                    : "ld";
                fprintf(out, "\t%s [%s+%s], %s\n", mn,
                        sparc_reg_name(add->ops[1].u.preg),
                        sparc_reg_name(add->ops[2].u.preg),
                        sparc_reg_name(ins->ops[0].u.preg));
                continue;
            }
            if (ds_idx[j] >= 0) {
                const MInst *ds = &mb->insts.data[(uint32_t)ds_idx[j]];
                switch ((int)ins->op) {
                    case MI_T2_B:
                        fprintf(out, "\tba %sBB%u_%u\n", lp, func_id, redir_blk(ctx, ins->ops[0].u.block_id));
                        break;
                    case MI_T2_BC:
                        fprintf(out, "\tcmp %s, %s\n",
                                sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
                        fprintf(out, "\tb%s %sBB%u_%u\n",
                                sparc_cond_cc(ins->ops[2].u.cond), lp, func_id,
                                redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_BCI:
                        fprintf(out, "\tcmp %s, %" PRId64 "\n",
                                sparc_reg_name(ins->ops[0].u.preg),
                                (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm);
                        fprintf(out, "\tb%s %sBB%u_%u\n",
                                sparc_cond_cc(ins->ops[2].u.cond), lp, func_id,
                                redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_BR_Z:
                        fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
                        fprintf(out, "\tbe %sBB%u_%u\n", lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
                        break;
                    case MI_T2_BR_NZ:
                        fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
                        fprintf(out, "\tbne %sBB%u_%u\n", lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
                        break;
                    case MI_T2_CALL:
                        fputs("\tcall ", out);
                        pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
                        fputc('\n', out);
                        break;
                    case MI_T2_CALL_IND:
                        fprintf(out, "\tcall %s\n", sparc_reg_name(ins->ops[0].u.preg));
                        break;
                    default:
                        break;
                }
                emit_inst_sparc32(ctx, mf, ds);
                continue;
            }
            emit_inst_sparc32(ctx, mf, ins);
        }

        free(ds_idx);
        free(ds_consumed);
        free(idx_ld_src);
        free(idx_ld_dst);
    }
}

static bool sparc32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    uint32_t func_id = mf->fn_index;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;
    ctx->pool      = (PirConstPool){0};
    ctx->lbl_seq   = 0u;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", NULL);
    sparc32_emit_blocks_opt(ctx, mod, mf, blk_redir, blk_skip);
    pir_asm_emit_func_epilogue(out, mod, target, mf, NULL);

    if (ctx->pool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < ctx->pool.len; ++i) {
            fprintf(out, "\t.p2align 3\n");
            fprintf(out, ".Lfc_%u_%u:\n", func_id, i);
            if (ctx->pool.data[i].width == 4u) {
                uint32_t w = (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 "\n", w);
            } else {
                uint32_t hi = (uint32_t)((ctx->pool.data[i].bits >> 32u) & 0xFFFFFFFFu);
                uint32_t lo = (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", hi, lo);
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, ".Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t.word %sBB%u_%u\n", lp, func_id, redir_blk(ctx, jt->targets[e]));
            }
        }
        fprintf(out, "\n");
    }

    pir_const_pool_free(&ctx->pool);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_sparc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)calloc(1u, sizeof(Sparc32AsmCtx));
    if (!ctx) abort();
    ctx->base.out         = out;
    ctx->base.target      = target;
    ctx->base.needs_quote = NULL;

    em->ctx                = ctx;
    em->emit_module_header = pir_asm_std_emit_header;
    em->emit_function      = sparc32_emit_function;
    em->emit_globals       = pir_asm_std_emit_globals;
    em->emit_module_footer = pir_asm_std_emit_footer;
}

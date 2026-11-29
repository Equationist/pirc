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

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
} Sparc32AsmCtx;

typedef struct {
    uint32_t id;
    uint8_t  width; /* 4 or 8 */
    uint64_t bits;
} SparcConstEntry;

typedef struct {
    SparcConstEntry *entries;
    uint32_t         len;
    uint32_t         cap;
    uint32_t         next_id;
} SparcConstPool;

static bool sparc_needs_sym_quote(const char *name) {
    (void)name;
    return false;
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
    switch (cc) {
        case MCOND_EQ: return "e";
        case MCOND_NE: return "ne";
        case MCOND_LT: return "l";
        case MCOND_LE: return "le";
        case MCOND_GT: return "g";
        case MCOND_GE: return "ge";
        case MCOND_CC: return "lu";   /* unsigned < (carry set on SPARC subcc) */
        case MCOND_LS: return "leu";  /* unsigned <= */
        case MCOND_HI: return "gu";   /* unsigned > */
        case MCOND_CS: return "geu";  /* unsigned >= */
        case MCOND_MI: return "neg";
        case MCOND_PL: return "pos";
        case MCOND_VS: return "vs";
        case MCOND_VC: return "vc";
        case MCOND_P:  return "a";
        case MCOND_NP: return "n";
    }
    return "e";
}

static uint32_t pool_add(SparcConstPool *pool, uint8_t width, uint64_t bits) {
    for (uint32_t i = 0u; i < pool->len; ++i) {
        if (pool->entries[i].width == width && pool->entries[i].bits == bits) {
            return pool->entries[i].id;
        }
    }
    if (pool->len == pool->cap) {
        uint32_t ncap = pool->cap ? pool->cap * 2u : 16u;
        pool->entries = (SparcConstEntry *)realloc(
            pool->entries, (size_t)ncap * sizeof(SparcConstEntry));
        if (!pool->entries) abort();
        pool->cap = ncap;
    }
    uint32_t id = pool->next_id++;
    pool->entries[pool->len].id    = id;
    pool->entries[pool->len].width = width;
    pool->entries[pool->len].bits  = bits;
    pool->len++;
    return id;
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

static void emit_mem_op(FILE *out, const char *mnem, const char *reg, const char *base, int64_t imm, bool is_store) {
    if (is_store) {
        if (imm == 0) fprintf(out, "\t%s %s, [%s]\n", mnem, reg, base);
        else if (imm > 0) fprintf(out, "\t%s %s, [%s+%" PRId64 "]\n", mnem, reg, base, imm);
        else fprintf(out, "\t%s %s, [%s%" PRId64 "]\n", mnem, reg, base, imm);
    } else {
        if (imm == 0) fprintf(out, "\t%s [%s], %s\n", mnem, base, reg);
        else if (imm > 0) fprintf(out, "\t%s [%s+%" PRId64 "], %s\n", mnem, base, imm, reg);
        else fprintf(out, "\t%s [%s%" PRId64 "], %s\n", mnem, base, imm, reg);
    }
}

static void emit_inst_sparc32(FILE *out, const PirTargetSpec *target, uint32_t func_id,
                              const MInst *ins, SparcConstPool *pool, uint32_t *lbl_seq) {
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
                fprintf(out, "\tsethi %%tle_hix22(%s), %s\n", sym, dn);
                fprintf(out, "\txor %s, %%tle_lox10(%s), %s\n", dn, sym, dn);
                fprintf(out, "\tadd %%g7, %s, %s\n", dn, dn);
                if (off != 0) {
                    if (fits_simm13(off)) fprintf(out, "\tadd %s, %" PRId64 ", %s\n", dn, off, dn);
                    else { emit_li_reg(out, "%g1", (uint32_t)(int32_t)off); fprintf(out, "\tadd %s, %%g1, %s\n", dn, dn); }
                }
            } else {
                if (off == 0) {
                    fprintf(out, "\tsethi %%hi(%s), %s\n", sym, dn);
                    fprintf(out, "\tor %s, %%lo(%s), %s\n", dn, sym, dn);
                } else {
                    fprintf(out, "\tsethi %%hi(%s%+lld), %s\n", sym, (long long)off, dn);
                    fprintf(out, "\tor %s, %%lo(%s%+lld), %s\n", dn, sym, (long long)off, dn);
                }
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
                emit_mem_op(out, ins->is_signed ? "ldsb" : "ldub", "%g2", br, imm, false);
                emit_mem_op(out, "ldub", "%g3", br, imm + 1, false);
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
                emit_mem_op(out, "ldub", "%g2", br, imm, false);
                emit_mem_op(out, "ldub", "%g3", br, imm + 1, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g2\n");
                emit_mem_op(out, "ldub", "%g3", br, imm + 2, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g2\n");
                emit_mem_op(out, "ldub", "%g3", br, imm + 3, false);
                fprintf(out, "\tsll %%g2, 8, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %s\n", dn);
            } else {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                                                    : "ld";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, mn, dn, br, imm, false);
            }
            break;
        }

        case MI_T2_ST: {
            const char *sn = sparc_reg_name(ins->ops[0].u.preg);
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
                fprintf(out, "\tsrl %s, 8, %%g2\n", sn);
                emit_mem_op(out, "stb", "%g2", br, imm, true);
                emit_mem_op(out, "stb", sn, br, imm + 1, true);
            } else if (unaligned && ins->width == 4u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 3)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                fprintf(out, "\tsrl %s, 24, %%g2\n", sn);
                emit_mem_op(out, "stb", "%g2", br, imm, true);
                fprintf(out, "\tsrl %s, 16, %%g2\n", sn);
                emit_mem_op(out, "stb", "%g2", br, imm + 1, true);
                fprintf(out, "\tsrl %s, 8, %%g2\n", sn);
                emit_mem_op(out, "stb", "%g2", br, imm + 2, true);
                emit_mem_op(out, "stb", sn, br, imm + 3, true);
            } else {
                const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "st";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, mn, sn, br, imm, true);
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
                    emit_mem_op(out, "ldub", "%g2", br, imm + (int64_t)k, false);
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
                emit_mem_op(out, "ld", sparc_reg_name(d), br, imm, false);
                emit_mem_op(out, "ld", sparc_fp_lo_name(d), br, imm + 4, false);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, "ld", sparc_reg_name(d), br, imm, false);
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
                    emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                }
            } else if (ins->width == 8u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + 4)) {
                    emit_li_reg(out, "%g1", (uint32_t)(int32_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                emit_mem_op(out, "st", sparc_reg_name(s), br, imm, true);
                emit_mem_op(out, "st", sparc_fp_lo_name(s), br, imm + 4, true);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, "st", sparc_reg_name(s), br, imm, true);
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

        case MI_T2_SUB:
            fprintf(out, "\tsub %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_MUL:
            fprintf(out, "\tsmul %s, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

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

        case MI_T2_SELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            uint32_t l_false = (*lbl_seq)++;
            uint32_t l_done  = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(cond));
            fprintf(out, "\tbe .L%u_s%u\n", func_id, l_false);
            fprintf(out, "\tnop\n");
            if (d != tv) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
            fprintf(out, "\tba .L%u_s%u\n", func_id, l_done);
            fprintf(out, "\tnop\n");
            fprintf(out, ".L%u_s%u:\n", func_id, l_false);
            if (d != fv) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FSELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            uint32_t l_false = (*lbl_seq)++;
            uint32_t l_done  = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(cond));
            fprintf(out, "\tbe .L%u_s%u\n", func_id, l_false);
            fprintf(out, "\tnop\n");
            if (d != tv) {
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
            }
            fprintf(out, "\tba .L%u_s%u\n", func_id, l_done);
            fprintf(out, "\tnop\n");
            fprintf(out, ".L%u_s%u:\n", func_id, l_false);
            if (d != fv) {
                fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
                if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(fv), sparc_fp_lo_name(d));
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

            /* Exact exclusive bounds after truncation toward zero:
             * x <= lo_excl  OR  x >= hi_excl  => out of bounds! */
            double lo_excl = 0.0, hi_excl = 0.0;
            uint32_t sat_lo = 0u, sat_hi = 0u;
            if (ins->is_signed) {
                if (iw == 1u)      { lo_excl = -129.0;        hi_excl = 128.0;        sat_lo = 0xFFFFFF80u; sat_hi = 0x7Fu; }
                else if (iw == 2u) { lo_excl = -32769.0;      hi_excl = 32768.0;      sat_lo = 0xFFFF8000u; sat_hi = 0x7FFFu; }
                else               { lo_excl = -2147483649.0; hi_excl = 2147483648.0; sat_lo = 0x80000000u; sat_hi = 0x7FFFFFFFu; }
            } else {
                lo_excl = -1.0; sat_lo = 0u;
                if (iw == 1u)      { hi_excl = 256.0;        sat_hi = 0xFFu; }
                else if (iw == 2u) { hi_excl = 65536.0;      sat_hi = 0xFFFFu; }
                else               { hi_excl = 4294967296.0; sat_hi = 0xFFFFFFFFu; }
            }

            uint32_t l_done = (*lbl_seq)++;
            if (mode == 1u || mode == 2u) {
                uint64_t lo_bits = 0u, hi_bits = 0u;
                memcpy(&lo_bits, &lo_excl, 8u);
                memcpy(&hi_bits, &hi_excl, 8u);
                uint32_t cid_lo = pool_add(pool, 8u, lo_bits);
                uint32_t cid_hi = pool_add(pool, 8u, hi_bits);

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
                fprintf(out, "\tfble .L%u_s%u\n", func_id, l_lo);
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
            /* Exact SPARCv8 FP branch predicates for PIR_OP_FCMP_OEQ..PIR_OP_FCMP_UGE (0..11):
             * 0:OEQ(fbe) 1:ONE(fblg) 2:OLT(fbl) 3:OLE(fble) 4:OGT(fbg) 5:OGE(fbge)
             * 6:UEQ(fbue) 7:UNE(fbne) 8:ULT(fbul) 9:ULE(fbule) 10:UGT(fbug) 11:UGE(fbuge) */
            static const char *const FBR_CC[12] = {
                "fbe", "fblg", "fbl", "fble", "fbg", "fbge",
                "fbue", "fbne", "fbul", "fbule", "fbug", "fbuge"
            };
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *an = sparc_reg_name(ins->ops[1].u.preg);
            const char *bn = sparc_reg_name(ins->ops[2].u.preg);
            uint32_t pred = ins->aux_id < 12u ? ins->aux_id : 0u;
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "\t%s %s, %s\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
            fprintf(out, "\tnop\n");
            fprintf(out, "\t%s .L%u_s%u\n", FBR_CC[pred], func_id, l_done);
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
            fprintf(out, "\tba .L%u_b%u\n\tnop\n", func_id, ins->ops[0].u.block_id);
            break;

        case MI_T2_BC:
            fprintf(out, "\tcmp %s, %s\n",
                    sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
            fprintf(out, "\tb%s .L%u_b%u\n\tnop\n",
                    sparc_cond_cc(ins->ops[2].u.cond), func_id, ins->ops[3].u.block_id);
            break;

        case MI_T2_BR_NZ:
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tbne .L%u_b%u\n\tnop\n", func_id, ins->ops[1].u.block_id);
            break;

        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tbe .L%u_b%u\n\tnop\n", func_id, ins->ops[1].u.block_id);
            break;

        case MI_T2_CALL:
            fprintf(out, "\tcall %s\n\tnop\n", ins->ops[0].u.sym.name);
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

        case MI_T2_RET:
            if (ins->aux_id == 1u) {
                fprintf(out, "\tjmp %%i7+12\n\trestore\n");
            } else {
                fprintf(out, "\tret\n\trestore\n");
            }
            break;

        case MI_T2_TRAP:
            fprintf(out, "\tunimp 0\n");
            break;

        default:
            break;
    }
}

static bool sparc32_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)em->ctx;
    (void)target;
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static bool sparc32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const PirFunction *fn = mf->pir_fn;
    uint32_t func_id = mf->fn_index;

    pir_asm_emit_section_directive(out, mod, target, fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    fprintf(out, "\t.p2align 2\n");
    pir_asm_emit_linkage(out, target, fn->linkage, fn->name, sparc_needs_sym_quote);
    fprintf(out, "\t.type %s, @function\n", fn->name);
    fprintf(out, "%s:\n", fn->name);

    SparcConstPool pool;
    memset(&pool, 0, sizeof(pool));
    uint32_t lbl_seq = 0u;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        fprintf(out, ".L%u_b%u:\n", func_id, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            emit_inst_sparc32(out, target, func_id, &blk->insts.data[j], &pool, &lbl_seq);
        }
    }

    fprintf(out, "\t.size %s, .-%s\n\n", fn->name, fn->name);

    if (pool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < pool.len; ++i) {
            fprintf(out, "\t.p2align 3\n");
            fprintf(out, ".Lfc_%u_%u:\n", func_id, pool.entries[i].id);
            if (pool.entries[i].width == 4u) {
                uint32_t w = (uint32_t)(pool.entries[i].bits & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 "\n", w);
            } else {
                uint32_t hi = (uint32_t)((pool.entries[i].bits >> 32u) & 0xFFFFFFFFu);
                uint32_t lo = (uint32_t)(pool.entries[i].bits & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", hi, lo);
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, ".Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t.word .L%u_b%u\n", func_id, jt->targets[e]);
            }
        }
        fprintf(out, "\n");
    }

    free(pool.entries);
    return true;
}

static bool sparc32_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                 const PirTargetSpec *target) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, sparc_needs_sym_quote);
}

static bool sparc32_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_sparc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Sparc32AsmCtx *ctx = (Sparc32AsmCtx *)calloc(1u, sizeof(Sparc32AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = sparc32_emit_header;
    em->emit_function      = sparc32_emit_function;
    em->emit_globals       = sparc32_emit_globals;
    em->emit_module_footer = sparc32_emit_footer;
}

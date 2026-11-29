/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) GAS Assembly Emitter.
 *
 * Targets: sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu.
 */

#include "backend/backend.h"
#include "backend/asm_common.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define SPARC64_CONV_OFF 2039 /* %fp + 2047 - 8 */

typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
} Sparc64AsmCtx;

static bool sparc64_needs_sym_quote(const char *name) {
    return name && name[0] == '.';
}

static const char *sparc64_reg_name(MPReg p) {
    static const char *const NAMES[64] = {
        "%g0",  "%g1",  "%g2",  "%g3",  "%g4",  "%g5",  "%g6",  "%g7",
        "%o0",  "%o1",  "%o2",  "%o3",  "%o4",  "%o5",  "%sp",  "%o7",
        "%l0",  "%l1",  "%l2",  "%l3",  "%l4",  "%l5",  "%l6",  "%l7",
        "%i0",  "%i1",  "%i2",  "%i3",  "%i4",  "%i5",  "%fp",  "%i7",
        "%f0",  "%f1",  "%f2",  "%f3",  "%f4",  "%f5",  "%f6",  "%f7",
        "%f8",  "%f9",  "%f10", "%f11", "%f12", "%f13", "%f14", "%f15",
        "%f16", "%f17", "%f18", "%f19", "%f20", "%f21", "%f22", "%f23",
        "%f24", "%f25", "%f26", "%f27", "%f28", "%f29", "%f30", "%f31"
    };
    return (p < 64u) ? NAMES[p] : "%g0";
}

typedef struct {
    uint64_t *vals;
    uint8_t  *widths;
    uint32_t  len;
    uint32_t  cap;
} Sparc64ConstPool;

static uint32_t sp64_pool_add(Sparc64ConstPool *cp, uint64_t val, uint8_t w) {
    for (uint32_t i = 0u; i < cp->len; ++i) {
        if (cp->widths[i] == w && cp->vals[i] == val) return i;
    }
    if (cp->len == cp->cap) {
        uint32_t ncap = cp->cap ? cp->cap * 2u : 16u;
        cp->vals   = (uint64_t *)realloc(cp->vals, (size_t)ncap * sizeof(uint64_t));
        cp->widths = (uint8_t  *)realloc(cp->widths, (size_t)ncap * sizeof(uint8_t));
        if (!cp->vals || !cp->widths) abort();
        cp->cap = ncap;
    }
    uint32_t id = cp->len++;
    cp->vals[id]   = val;
    cp->widths[id] = w;
    return id;
}

static bool fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static void emit_li64_reg(FILE *out, const char *reg, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (fits_simm13(sv)) {
        fprintf(out, "\tmov %" PRId64 ", %s\n", sv, reg);
        return;
    }
    if (val <= 0xFFFFFFFFu) {
        uint32_t hi = (uint32_t)(val >> 10u);
        uint32_t lo = (uint32_t)(val & 0x3FFu);
        fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, reg);
        if (lo != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", reg, lo, reg);
        return;
    }
    if (sv >= -0x80000000LL && sv < 0) {
        uint32_t nval = (uint32_t)(~val);
        uint32_t hi = nval >> 10u;
        int32_t  lo = (int32_t)(val & 0x3FFu) - 1024;
        fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, reg);
        fprintf(out, "\txor %s, %" PRId32 ", %s\n", reg, lo, reg);
        return;
    }
    const char *tmp = (strcmp(reg, "%g1") == 0) ? "%g2" : "%g1";
    uint32_t hi32 = (uint32_t)(val >> 32u);
    uint32_t lo32 = (uint32_t)(val & 0xFFFFFFFFu);
    fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi32 >> 10u, tmp);
    if ((hi32 & 0x3FFu) != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", tmp, hi32 & 0x3FFu, tmp);
    fprintf(out, "\tsllx %s, 32, %s\n", tmp, tmp);
    fprintf(out, "\tsethi %" PRIu32 ", %s\n", lo32 >> 10u, reg);
    if ((lo32 & 0x3FFu) != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", reg, lo32 & 0x3FFu, reg);
    fprintf(out, "\tor %s, %s, %s\n", reg, tmp, reg);
}

static void emit_sym_addr_reg(FILE *out, const char *reg, const char *sym, int64_t off) {
    if (off == 0) {
        fprintf(out, "\tsethi %%hi(%s), %s\n", sym, reg);
        fprintf(out, "\tor %s, %%lo(%s), %s\n", reg, sym, reg);
    } else {
        fprintf(out, "\tsethi %%hi(%s%+lld), %s\n", sym, (long long)off, reg);
        fprintf(out, "\tor %s, %%lo(%s%+lld), %s\n", reg, sym, (long long)off, reg);
    }
}

static const char *emit_addr_g1(FILE *out, MPReg base, int64_t disp, int64_t *out_imm) {
    const char *bn = sparc64_reg_name(base);
    if (fits_simm13(disp)) {
        *out_imm = disp;
        return bn;
    }
    emit_li64_reg(out, "%g1", (uint64_t)disp);
    fprintf(out, "\tadd %s, %%g1, %%g1\n", bn);
    *out_imm = 0;
    return "%g1";
}

static void emit_mem_op(FILE *out, const char *mnem, const char *reg,
                        const char *base, int64_t imm, bool is_store) {
    if (is_store) {
        if (imm == 0)     fprintf(out, "\t%s %s, [%s]\n", mnem, reg, base);
        else if (imm > 0) fprintf(out, "\t%s %s, [%s+%" PRId64 "]\n", mnem, reg, base, imm);
        else              fprintf(out, "\t%s %s, [%s%" PRId64 "]\n", mnem, reg, base, imm);
    } else {
        if (imm == 0)     fprintf(out, "\t%s [%s], %s\n", mnem, base, reg);
        else if (imm > 0) fprintf(out, "\t%s [%s+%" PRId64 "], %s\n", mnem, base, imm, reg);
        else              fprintf(out, "\t%s [%s%" PRId64 "], %s\n", mnem, base, imm, reg);
    }
}

static const char *sp64_int_br(MCond c) {
    switch (c) {
        case MCOND_EQ: return "be";
        case MCOND_NE: return "bne";
        case MCOND_LT: return "bl";
        case MCOND_LE: return "ble";
        case MCOND_GT: return "bg";
        case MCOND_GE: return "bge";
        case MCOND_CC: return "blu";
        case MCOND_LS: return "bleu";
        case MCOND_HI: return "bgu";
        case MCOND_CS: return "bgeu";
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP: return "be";
    }
    return "be";
}

static const char *sp64_fp_br(MCond c, uint32_t unord) {
    if (c == MCOND_VC) return "fbo";
    if (c == MCOND_VS) return "fbu";
    if (unord != 0u) {
        switch (c) {
            case MCOND_EQ: return "fbue";
            case MCOND_NE: return "fbne";
            case MCOND_LT: return "fbul";
            case MCOND_LE: return "fbule";
            case MCOND_GT: return "fbug";
            case MCOND_GE: return "fbuge";
            case MCOND_CS: case MCOND_CC: case MCOND_MI: case MCOND_PL:
            case MCOND_VS: case MCOND_VC: case MCOND_HI: case MCOND_LS:
            case MCOND_P:  case MCOND_NP: return "fbue";
        }
    }
    switch (c) {
        case MCOND_EQ: return "fbe";
        case MCOND_NE: return "fblg";
        case MCOND_LT: return "fbl";
        case MCOND_LE: return "fble";
        case MCOND_GT: return "fbg";
        case MCOND_GE: return "fbge";
        case MCOND_CS: case MCOND_CC: case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC: case MCOND_HI: case MCOND_LS:
        case MCOND_P:  case MCOND_NP: return "fbe";
    }
    return "fbe";
}

static void emit_inst_sparc64(FILE *out, const PirTargetSpec *target, uint32_t func_id,
                              const MInst *ins, Sparc64ConstPool *pool, uint32_t *lbl_seq) {
    switch ((int)ins->op) {
        case MI_T2_LI:
            emit_li64_reg(out, sparc64_reg_name(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
            break;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", sparc64_reg_name(s), sparc64_reg_name(d));
            break;
        }

        case MI_T2_SYM_ADDR: {
            const char *dn  = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off     = ins->ops[1].u.sym.offset;
            if (ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os)) {
                fprintf(out, "\tsethi %%tle_hix22(%s), %s\n", sym, dn);
                fprintf(out, "\txor %s, %%tle_lox10(%s), %s\n", dn, sym, dn);
                fprintf(out, "\tadd %%g7, %s, %s\n", dn, dn);
                if (off != 0) {
                    if (fits_simm13(off)) fprintf(out, "\tadd %s, %" PRId64 ", %s\n", dn, off, dn);
                    else { emit_li64_reg(out, "%g1", (uint64_t)off); fprintf(out, "\tadd %s, %%g1, %s\n", dn, dn); }
                }
            } else {
                emit_sym_addr_reg(out, dn, sym, off);
            }
            break;
        }

        case MI_T2_PUSH: {
            int64_t neg_fsz = ins->ops[0].u.imm;
            if (fits_simm13(neg_fsz)) {
                fprintf(out, "\tsave %%sp, %" PRId64 ", %%sp\n", neg_fsz);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)neg_fsz);
                fprintf(out, "\tsave %%sp, %%g1, %%sp\n");
            }
            break;
        }

        case MI_T2_RET:
            fprintf(out, "\tret\n\trestore\n");
            break;

        case MI_T2_LD: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li64_reg(out, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc64_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                emit_mem_op(out, "ldub", "%g2", br, imm, false);
                for (uint8_t k = 1u; k < ins->width; ++k) {
                    emit_mem_op(out, "ldub", "%g3", br, imm + (int64_t)k, false);
                    fprintf(out, "\tsllx %%g2, 8, %%g2\n");
                    fprintf(out, "\tor %%g2, %%g3, %%g2\n");
                }
                fprintf(out, "\tmov %%g2, %s\n", dn);
            } else {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                               : (ins->width == 4u) ? (ins->is_signed ? "ldsw" : "lduw")
                                                    : "ldx";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, mn, dn, br, imm, false);
            }
            break;
        }

        case MI_T2_ST: {
            const char *sn = sparc64_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li64_reg(out, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc64_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    uint8_t sh = (uint8_t)((ins->width - 1u - k) * 8u);
                    if (sh > 0u) {
                        fprintf(out, "\tsrlx %s, %u, %%g2\n", sn, (unsigned)sh);
                        emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                    } else {
                        emit_mem_op(out, "stb", sn, br, imm + (int64_t)k, true);
                    }
                }
            } else {
                const char *mn = (ins->width == 1u) ? "stb"
                               : (ins->width == 2u) ? "sth"
                               : (ins->width == 4u) ? "stw" : "stx";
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
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li64_reg(out, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc64_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit_mem_op(out, "ldub", "%g2", br, imm + (int64_t)k, false);
                    fprintf(out, "\tstb %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + (int)k);
                }
                fprintf(out, "\t%s [%%fp+%d], %s\n",
                        ins->width == 8u ? "ldd" : "ld", SPARC64_CONV_OFF, sparc64_reg_name(d));
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, ins->width == 8u ? "ldd" : "ld", sparc64_reg_name(d), br, imm, false);
            }
            break;
        }

        case MI_T2_VST: {
            MPReg s = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned) {
                fprintf(out, "\t%s %s, [%%fp+%d]\n",
                        ins->width == 8u ? "std" : "st", sparc64_reg_name(s), SPARC64_CONV_OFF);
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li64_reg(out, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc64_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    fprintf(out, "\tldub [%%fp+%d], %%g2\n", SPARC64_CONV_OFF + (int)k);
                    emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                }
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                emit_mem_op(out, ins->width == 8u ? "std" : "st", sparc64_reg_name(s), br, imm, true);
            }
            break;
        }

        case MI_T2_ADD: case MI_T2_SUB: case MI_T2_MUL:
        case MI_T2_AND: case MI_T2_OR:  case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_DIV: {
            const char *mn = (ins->op == MI_T2_ADD) ? "add"
                           : (ins->op == MI_T2_SUB) ? "sub"
                           : (ins->op == MI_T2_MUL) ? "mulx"
                           : (ins->op == MI_T2_AND) ? "and"
                           : (ins->op == MI_T2_OR)  ? "or"
                           : (ins->op == MI_T2_XOR) ? "xor"
                           : (ins->op == MI_T2_SHL) ? "sllx"
                           : (ins->op == MI_T2_LSR) ? "srlx"
                           : (ins->op == MI_T2_ASR) ? "srax"
                           : (ins->is_signed ? "sdivx" : "udivx");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc64_reg_name(ins->ops[1].u.preg),
                    sparc64_reg_name(ins->ops[2].u.preg),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_ADDI: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (strcmp(dn, sn) != 0) fprintf(out, "\tmov %s, %s\n", sn, dn);
            } else if (fits_simm13(imm)) {
                fprintf(out, "\tadd %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)imm);
                fprintf(out, "\tadd %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_EXT: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            if (ins->is_signed) {
                if (ins->width == 1u) {
                    fprintf(out, "\tsllx %s, 56, %s\n\tsrax %s, 56, %s\n", sn, dn, dn, dn);
                } else if (ins->width == 2u) {
                    fprintf(out, "\tsllx %s, 48, %s\n\tsrax %s, 48, %s\n", sn, dn, dn, dn);
                } else if (ins->width == 4u) {
                    fprintf(out, "\tsra %s, 0, %s\n", sn, dn);
                } else if (strcmp(dn, sn) != 0) {
                    fprintf(out, "\tmov %s, %s\n", sn, dn);
                }
            } else {
                if (ins->width == 1u) {
                    fprintf(out, "\tand %s, 255, %s\n", sn, dn);
                } else if (ins->width == 2u) {
                    fprintf(out, "\tsllx %s, 48, %s\n\tsrlx %s, 48, %s\n", sn, dn, dn, dn);
                } else if (ins->width == 4u) {
                    fprintf(out, "\tsrl %s, 0, %s\n", sn, dn);
                } else if (strcmp(dn, sn) != 0) {
                    fprintf(out, "\tmov %s, %s\n", sn, dn);
                }
            }
            break;
        }

        case MI_T2_CMP_SET: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *an = sparc64_reg_name(ins->ops[1].u.preg);
            const char *bn = sparc64_reg_name(ins->ops[2].u.preg);
            MCond mc       = ins->ops[3].u.cond;
            uint32_t l = (*lbl_seq)++;
            fprintf(out, "\tcmp %s, %s\n", an, bn);
            fprintf(out, "\t%s %%xcc, .L%u_s%u\n", sp64_int_br(mc), func_id, l);
            fprintf(out, "\tmov 1, %s\n", dn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l);
            break;
        }

        case MI_T2_SELECT: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *cn = sparc64_reg_name(ins->ops[1].u.preg);
            const char *tn = sparc64_reg_name(ins->ops[2].u.preg);
            const char *fn = sparc64_reg_name(ins->ops[3].u.preg);
            uint32_t l_f = (*lbl_seq)++, l_e = (*lbl_seq)++;
            fprintf(out, "\tand %s, 255, %%g1\n", cn);
            fprintf(out, "\tcmp %%g1, 0\n");
            fprintf(out, "\tbe %%xcc, .L%u_s%u\n\tnop\n", func_id, l_f);
            if (strcmp(dn, tn) != 0) fprintf(out, "\tmov %s, %s\n", tn, dn);
            fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_e);
            fprintf(out, ".L%u_s%u:\n", func_id, l_f);
            if (strcmp(dn, fn) != 0) fprintf(out, "\tmov %s, %s\n", fn, dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_e);
            break;
        }

        case MI_T2_FSELECT: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *cn = sparc64_reg_name(ins->ops[1].u.preg);
            const char *tn = sparc64_reg_name(ins->ops[2].u.preg);
            const char *fn = sparc64_reg_name(ins->ops[3].u.preg);
            const char *fm = (ins->width == 8u) ? "fmovd" : "fmovs";
            uint32_t l_f = (*lbl_seq)++, l_e = (*lbl_seq)++;
            fprintf(out, "\tand %s, 255, %%g1\n", cn);
            fprintf(out, "\tcmp %%g1, 0\n");
            fprintf(out, "\tbe %%xcc, .L%u_s%u\n\tnop\n", func_id, l_f);
            if (strcmp(dn, tn) != 0) fprintf(out, "\t%s %s, %s\n", fm, tn, dn);
            fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_e);
            fprintf(out, ".L%u_s%u:\n", func_id, l_f);
            if (strcmp(dn, fn) != 0) fprintf(out, "\t%s %s, %s\n", fm, fn, dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_e);
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            uint32_t cid = sp64_pool_add(pool, (uint64_t)ins->ops[1].u.imm, ins->width);
            char sym[64];
            snprintf(sym, sizeof(sym), ".Lfc_%u_%u", func_id, cid);
            emit_sym_addr_reg(out, "%g1", sym, 0);
            fprintf(out, "\t%s [%%g1], %s\n",
                    ins->width == 8u ? "ldd" : "ld",
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "fmovd" : "fmovs",
                        sparc64_reg_name(s), sparc64_reg_name(d));
            }
            break;
        }

        case MI_T2_VMOV_S2G: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            if (ins->width == 8u) {
                fprintf(out, "\tstd %s, [%%fp+%d]\n\tldx [%%fp+%d], %s\n",
                        sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
            } else {
                fprintf(out, "\tst %s, [%%fp+%d]\n\tlduw [%%fp+%d], %s\n",
                        sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
            }
            break;
        }

        case MI_T2_VMOV_G2S: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            if (ins->width == 8u) {
                fprintf(out, "\tstx %s, [%%fp+%d]\n\tldd [%%fp+%d], %s\n",
                        sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
            } else {
                fprintf(out, "\tstw %s, [%%fp+%d]\n\tld [%%fp+%d], %s\n",
                        sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
            }
            break;
        }

        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: {
            bool is_d = (ins->width == 8u);
            const char *mn = (ins->op == MI_T2_FADD) ? (is_d ? "faddd" : "fadds")
                           : (ins->op == MI_T2_FSUB) ? (is_d ? "fsubd" : "fsubs")
                           : (ins->op == MI_T2_FMUL) ? (is_d ? "fmuld" : "fmuls")
                                                     : (is_d ? "fdivd" : "fdivs");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc64_reg_name(ins->ops[1].u.preg),
                    sparc64_reg_name(ins->ops[2].u.preg),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_FNEG:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "fnegd" : "fnegs",
                    sparc64_reg_name(ins->ops[1].u.preg), sparc64_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FABS:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "fabsd" : "fabss",
                    sparc64_reg_name(ins->ops[1].u.preg), sparc64_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FSQRT:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "fsqrtd" : "fsqrts",
                    sparc64_reg_name(ins->ops[1].u.preg), sparc64_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_F2F: {
            const char *mn = (ins->width == 8u) ? "fstod" : "fdtos";
            fprintf(out, "\t%s %s, %s\n", mn,
                    sparc64_reg_name(ins->ops[1].u.preg), sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_FCVT_I2F: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            bool is_d = (ins->width == 8u);
            if (ins->is_signed) {
                fprintf(out, "\tstx %s, [%%fp+%d]\n", sn, SPARC64_CONV_OFF);
                fprintf(out, "\tldd [%%fp+%d], %%f30\n", SPARC64_CONV_OFF);
                fprintf(out, "\t%s %%f30, %s\n", is_d ? "fxtod" : "fxtos", dn);
            } else {
                uint32_t l_hi = (*lbl_seq)++, l_done = (*lbl_seq)++;
                fprintf(out, "\tcmp %s, 0\n", sn);
                fprintf(out, "\tbl %%xcc, .L%u_s%u\n\tnop\n", func_id, l_hi);
                fprintf(out, "\tstx %s, [%%fp+%d]\n", sn, SPARC64_CONV_OFF);
                fprintf(out, "\tldd [%%fp+%d], %%f30\n", SPARC64_CONV_OFF);
                fprintf(out, "\t%s %%f30, %s\n", is_d ? "fxtod" : "fxtos", dn);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_hi);
                fprintf(out, "\tsrlx %s, 1, %%g1\n", sn);
                fprintf(out, "\tand %s, 1, %%g2\n", sn);
                fprintf(out, "\tor %%g1, %%g2, %%g1\n");
                fprintf(out, "\tstx %%g1, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tldd [%%fp+%d], %%f30\n", SPARC64_CONV_OFF);
                fprintf(out, "\t%s %%f30, %s\n", is_d ? "fxtod" : "fxtos", dn);
                fprintf(out, "\t%s %s, %s, %s\n", is_d ? "faddd" : "fadds", dn, dn, dn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            break;
        }

        case MI_T2_FCVT_F2I: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            bool src_d = (ins->aux_width == 8u);
            uint8_t dw = ins->width;
            if (src_d) fprintf(out, "\tfmovd %s, %%f30\n", sn);
            else       fprintf(out, "\tfstod %s, %%f30\n", sn);

            uint32_t l_done = (*lbl_seq)++, l_nan = (*lbl_seq)++, l_min = (*lbl_seq)++,
                     l_max  = (*lbl_seq)++, l_ok  = (*lbl_seq)++;

            fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f30\n");
            fprintf(out, "\tfbu %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_nan);

            if (ins->is_signed) {
                uint64_t min_d = 0u, max_d = 0u;
                uint64_t min_i = 0u, max_i = 0u;
                if (dw == 1u) {
                    min_d = UINT64_C(0xC060000000000000);
                    max_d = UINT64_C(0x405FC00000000000);
                    min_i = UINT64_C(0xFFFFFFFFFFFFFF80); max_i = 127u;
                } else if (dw == 2u) {
                    min_d = UINT64_C(0xC0E0000000000000);
                    max_d = UINT64_C(0x40DFFFC000000000);
                    min_i = UINT64_C(0xFFFFFFFFFFFF8000); max_i = 32767u;
                } else if (dw == 4u) {
                    min_d = UINT64_C(0xC1E0000000000000);
                    max_d = UINT64_C(0x41DFFFFFFFC00000);
                    min_i = UINT64_C(0xFFFFFFFF80000000); max_i = UINT64_C(0x7FFFFFFF);
                } else {
                    min_d = UINT64_C(0xC3E0000000000000);
                    max_d = UINT64_C(0x43E0000000000000);
                    min_i = UINT64_C(0x8000000000000000); max_i = UINT64_C(0x7FFFFFFFFFFFFFFF);
                }
                uint32_t cmin = sp64_pool_add(pool, min_d, 8u);
                uint32_t cmax = sp64_pool_add(pool, max_d, 8u);
                char smin[64], smax[64];
                snprintf(smin, sizeof(smin), ".Lfc_%u_%u", func_id, cmin);
                snprintf(smax, sizeof(smax), ".Lfc_%u_%u", func_id, cmax);

                emit_sym_addr_reg(out, "%g1", smin, 0);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\tfble %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_min);

                emit_sym_addr_reg(out, "%g1", smax, 0);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_max);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_ok);

                fprintf(out, ".L%u_s%u:\n\tmov 0, %s\n\tba .L%u_s%u\n\tnop\n", func_id, l_nan, dn, func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_min);
                emit_li64_reg(out, dn, min_i);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_max);
                emit_li64_reg(out, dn, max_i);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_ok);
                fprintf(out, "\tfdtox %%f30, %%f30\n");
                fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else {
                uint32_t czero = sp64_pool_add(pool, 0u, 8u);
                char szero[64];
                snprintf(szero, sizeof(szero), ".Lfc_%u_%u", func_id, czero);
                emit_sym_addr_reg(out, "%g1", szero, 0);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\tfble %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_nan);

                if (dw < 8u) {
                    uint64_t max_d = (dw == 1u) ? UINT64_C(0x406FE00000000000)
                                   : (dw == 2u) ? UINT64_C(0x40EFFFE000000000)
                                                : UINT64_C(0x41EFFFFFFFE00000);
                    uint64_t max_u = (dw == 1u) ? 255u : (dw == 2u) ? 65535u : UINT64_C(0xFFFFFFFF);
                    uint32_t cmax = sp64_pool_add(pool, max_d, 8u);
                    char smax[64];
                    snprintf(smax, sizeof(smax), ".Lfc_%u_%u", func_id, cmax);
                    emit_sym_addr_reg(out, "%g1", smax, 0);
                    fprintf(out, "\tldd [%%g1], %%f28\n");
                    fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                    fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_max);
                    fprintf(out, "\tfdtox %%f30, %%f30\n");
                    fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                    fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                    fprintf(out, ".L%u_s%u:\n\tmov 0, %s\n\tba .L%u_s%u\n\tnop\n", func_id, l_nan, dn, func_id, l_done);
                    fprintf(out, ".L%u_s%u:\n", func_id, l_max);
                    emit_li64_reg(out, dn, max_u);
                    fprintf(out, ".L%u_s%u:\n", func_id, l_done);
                } else {
                    uint32_t c2p64 = sp64_pool_add(pool, UINT64_C(0x43F0000000000000), 8u);
                    uint32_t c2p63 = sp64_pool_add(pool, UINT64_C(0x43E0000000000000), 8u);
                    char s64[64], s63[64];
                    snprintf(s64, sizeof(s64), ".Lfc_%u_%u", func_id, c2p64);
                    snprintf(s63, sizeof(s63), ".Lfc_%u_%u", func_id, c2p63);

                    emit_sym_addr_reg(out, "%g1", s64, 0);
                    fprintf(out, "\tldd [%%g1], %%f28\n");
                    fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                    fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_max);

                    emit_sym_addr_reg(out, "%g1", s63, 0);
                    fprintf(out, "\tldd [%%g1], %%f28\n");
                    fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                    fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_min);

                    fprintf(out, "\tfdtox %%f30, %%f30\n");
                    fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                    fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);

                    fprintf(out, ".L%u_s%u:\n", func_id, l_min);
                    fprintf(out, "\tfsubd %%f30, %%f28, %%f30\n");
                    fprintf(out, "\tfdtox %%f30, %%f30\n");
                    fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                    fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                    fprintf(out, "\tmov 1, %%g1\n\tsllx %%g1, 63, %%g1\n");
                    fprintf(out, "\txor %s, %%g1, %s\n", dn, dn);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);

                    fprintf(out, ".L%u_s%u:\n\tmov 0, %s\n\tba .L%u_s%u\n\tnop\n", func_id, l_nan, dn, func_id, l_done);
                    fprintf(out, ".L%u_s%u:\n\tmov -1, %s\n", func_id, l_max, dn);
                    fprintf(out, ".L%u_s%u:\n", func_id, l_done);
                }
            }
            break;
        }

        case MI_T2_FCMP_SET: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *an = sparc64_reg_name(ins->ops[1].u.preg);
            const char *bn = sparc64_reg_name(ins->ops[2].u.preg);
            MCond mc       = ins->ops[3].u.cond;
            uint32_t l = (*lbl_seq)++;
            fprintf(out, "\t%s %%fcc0, %s, %s\n", ins->width == 8u ? "fcmpd" : "fcmps", an, bn);
            fprintf(out, "\t%s %%fcc0, .L%u_s%u\n", sp64_fp_br(mc, ins->aux_id), func_id, l);
            fprintf(out, "\tmov 1, %s\n", dn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, ".L%u_s%u:\n", func_id, l);
            break;
        }

        case MI_T2_B:
            fprintf(out, "\tba .L%u_b%u\n\tnop\n", func_id, ins->ops[0].u.block_id);
            break;

        case MI_T2_BC: {
            const char *an = sparc64_reg_name(ins->ops[0].u.preg);
            const char *bn = sparc64_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            fprintf(out, "\tcmp %s, %s\n", an, bn);
            fprintf(out, "\t%s %%xcc, .L%u_b%u\n\tnop\n", sp64_int_br(mc), func_id, ins->ops[3].u.block_id);
            break;
        }

        case MI_T2_BR_NZ:
            fprintf(out, "\tand %s, 255, %%g1\n", sparc64_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tcmp %%g1, 0\n");
            fprintf(out, "\tbne %%xcc, .L%u_b%u\n\tnop\n", func_id, ins->ops[1].u.block_id);
            break;

        case MI_T2_SWITCH_TBL: {
            const char *idx = sparc64_reg_name(ins->ops[0].u.preg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            char sym[64];
            snprintf(sym, sizeof(sym), ".Ljt_%u_%u", func_id, jtid);
            emit_sym_addr_reg(out, "%g1", sym, 0);
            fprintf(out, "\tsllx %s, 3, %%g2\n", idx);
            fprintf(out, "\tldx [%%g1+%%g2], %%g1\n");
            fprintf(out, "\tjmp %%g1\n\tnop\n");
            break;
        }

        case MI_T2_CALL:
            fprintf(out, "\tcall %s\n\tnop\n", ins->ops[0].u.sym.name);
            break;

        case MI_T2_CALL_IND:
            fprintf(out, "\tcall %s\n\tnop\n", sparc64_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_DMB:
            fprintf(out, "\tmembar #LoadLoad | #LoadStore | #StoreLoad | #StoreStore\n");
            break;

        case MI_T2_ATOMIC_RMW: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *pn = sparc64_reg_name(ins->ops[1].u.preg);
            const char *vn = sparc64_reg_name(ins->ops[2].u.preg);
            uint32_t op = ins->aux_id;
            uint32_t l_retry = (*lbl_seq)++;
            fprintf(out, "\tmembar #LoadLoad | #LoadStore | #StoreLoad | #StoreStore\n");
            if (ins->width == 8u) {
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                fprintf(out, "\tldx [%s], %%g2\n", pn);
                if (op == 0u)      fprintf(out, "\tadd %%g2, %s, %%g3\n", vn);
                else if (op == 1u) fprintf(out, "\tsub %%g2, %s, %%g3\n", vn);
                else if (op == 2u) fprintf(out, "\tand %%g2, %s, %%g3\n", vn);
                else if (op == 3u) fprintf(out, "\tor %%g2, %s, %%g3\n", vn);
                else if (op == 4u) fprintf(out, "\txor %%g2, %s, %%g3\n", vn);
                else               fprintf(out, "\tmov %s, %%g3\n", vn);
                fprintf(out, "\tcasx [%s], %%g2, %%g3\n", pn);
                fprintf(out, "\tcmp %%g3, %%g2\n");
                fprintf(out, "\tbne %%xcc, .L%u_s%u\n\tnop\n", func_id, l_retry);
                fprintf(out, "\tmov %%g2, %s\n", dn);
            } else if (ins->width == 4u) {
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                fprintf(out, "\tlduw [%s], %%g2\n", pn);
                if (op == 0u)      fprintf(out, "\tadd %%g2, %s, %%g3\n", vn);
                else if (op == 1u) fprintf(out, "\tsub %%g2, %s, %%g3\n", vn);
                else if (op == 2u) fprintf(out, "\tand %%g2, %s, %%g3\n", vn);
                else if (op == 3u) fprintf(out, "\tor %%g2, %s, %%g3\n", vn);
                else if (op == 4u) fprintf(out, "\txor %%g2, %s, %%g3\n", vn);
                else               fprintf(out, "\tmov %s, %%g3\n", vn);
                fprintf(out, "\tcas [%s], %%g2, %%g3\n", pn);
                fprintf(out, "\tcmp %%g3, %%g2\n");
                fprintf(out, "\tbne %%icc, .L%u_s%u\n\tnop\n", func_id, l_retry);
                fprintf(out, "\tsrl %%g2, 0, %s\n", dn);
            } else {
                uint32_t mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                uint32_t l_ok = (*lbl_seq)++;
                fprintf(out, "\tandn %s, 3, %%g1\n", pn);
                fprintf(out, "\tand %s, 3, %%g4\n", pn);
                fprintf(out, "\tmov %u, %%g2\n", (unsigned)(4u - ins->width));
                fprintf(out, "\tsub %%g2, %%g4, %%g4\n");
                fprintf(out, "\tsllx %%g4, 3, %%g4\n");
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                fprintf(out, "\tlduw [%%g1], %%g2\n");
                fprintf(out, "\tsrl %%g2, %%g4, %%g3\n");
                if (mask == 0xFFu) fprintf(out, "\tand %%g3, 255, %%g3\n");
                else               fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                fprintf(out, "\tstw %%g3, [%%fp+%d]\n", SPARC64_CONV_OFF);
                if (op == 0u)      fprintf(out, "\tadd %%g3, %s, %%g3\n", vn);
                else if (op == 1u) fprintf(out, "\tsub %%g3, %s, %%g3\n", vn);
                else if (op == 2u) fprintf(out, "\tand %%g3, %s, %%g3\n", vn);
                else if (op == 3u) fprintf(out, "\tor %%g3, %s, %%g3\n", vn);
                else if (op == 4u) fprintf(out, "\txor %%g3, %s, %%g3\n", vn);
                else               fprintf(out, "\tmov %s, %%g3\n", vn);
                if (mask == 0xFFu) fprintf(out, "\tand %%g3, 255, %%g3\n");
                else               fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                fprintf(out, "\tsll %%g3, %%g4, %%g3\n");
                fprintf(out, "\tstw %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + 4);
                if (mask == 0xFFu) fprintf(out, "\tmov 255, %%g2\n");
                else               fprintf(out, "\tsethi 64, %%g2\n\tsub %%g2, 1, %%g2\n");
                fprintf(out, "\tsll %%g2, %%g4, %%g2\n");
                fprintf(out, "\tlduw [%%fp+%d], %%g4\n", SPARC64_CONV_OFF + 4);
                fprintf(out, "\tandn %%g4, %%g2, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g3\n");
                fprintf(out, "\tcas [%%g1], %%g4, %%g3\n");
                fprintf(out, "\tcmp %%g3, %%g4\n");
                fprintf(out, "\tbe %%icc, .L%u_s%u\n\tnop\n", func_id, l_ok);
                fprintf(out, "\tand %s, 3, %%g4\n", pn);
                fprintf(out, "\tmov %u, %%g2\n", (unsigned)(4u - ins->width));
                fprintf(out, "\tsub %%g2, %%g4, %%g4\n");
                fprintf(out, "\tba .L%u_s%u\n\tsllx %%g4, 3, %%g4\n", func_id, l_retry);
                fprintf(out, ".L%u_s%u:\n", func_id, l_ok);
                fprintf(out, "\tlduw [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
            }
            fprintf(out, "\tmembar #LoadLoad | #LoadStore | #StoreLoad | #StoreStore\n");
            break;
        }

        case MI_T2_ATOMIC_CAS: {
            const char *old_n = sparc64_reg_name(ins->ops[0].u.preg);
            const char *ok_n  = sparc64_reg_name(ins->ops[1].u.preg);
            const char *pn    = sparc64_reg_name(ins->ops[2].u.preg);
            const char *en    = sparc64_reg_name(ins->ops[3].u.preg);
            const char *dn    = sparc64_reg_name(ins->ops[4].u.preg);
            fprintf(out, "\tmembar #LoadLoad | #LoadStore | #StoreLoad | #StoreStore\n");
            if (ins->width == 8u) {
                uint32_t l = (*lbl_seq)++;
                fprintf(out, "\tmov %s, %%g3\n", dn);
                fprintf(out, "\tmov %s, %%g2\n", en);
                fprintf(out, "\tcasx [%s], %%g2, %%g3\n", pn);
                fprintf(out, "\tcmp %%g3, %%g2\n");
                fprintf(out, "\tmov %%g3, %s\n", old_n);
                fprintf(out, "\tbe %%xcc, .L%u_s%u\n", func_id, l);
                fprintf(out, "\tmov 1, %s\n", ok_n);
                fprintf(out, "\tmov 0, %s\n", ok_n);
                fprintf(out, ".L%u_s%u:\n", func_id, l);
            } else if (ins->width == 4u) {
                uint32_t l = (*lbl_seq)++;
                fprintf(out, "\tsrl %s, 0, %%g3\n", dn);
                fprintf(out, "\tsrl %s, 0, %%g2\n", en);
                fprintf(out, "\tcas [%s], %%g2, %%g3\n", pn);
                fprintf(out, "\tcmp %%g3, %%g2\n");
                fprintf(out, "\tsrl %%g3, 0, %s\n", old_n);
                fprintf(out, "\tbe %%icc, .L%u_s%u\n", func_id, l);
                fprintf(out, "\tmov 1, %s\n", ok_n);
                fprintf(out, "\tmov 0, %s\n", ok_n);
                fprintf(out, ".L%u_s%u:\n", func_id, l);
            } else {
                uint32_t mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                uint32_t l_retry = (*lbl_seq)++, l_fail = (*lbl_seq)++, l_done = (*lbl_seq)++;
                fprintf(out, "\tandn %s, 3, %%g1\n", pn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                fprintf(out, "\tand %s, 3, %%g4\n", pn);
                fprintf(out, "\tmov %u, %%g2\n", (unsigned)(4u - ins->width));
                fprintf(out, "\tsub %%g2, %%g4, %%g4\n");
                fprintf(out, "\tsllx %%g4, 3, %%g4\n");
                fprintf(out, "\tlduw [%%g1], %%g2\n");
                fprintf(out, "\tsrl %%g2, %%g4, %%g3\n");
                if (mask == 0xFFu) {
                    fprintf(out, "\tand %%g3, 255, %%g3\n");
                    fprintf(out, "\tand %s, 255, %%g2\n", en);
                } else {
                    fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                    fprintf(out, "\tsllx %s, 48, %%g2\n\tsrlx %%g2, 48, %%g2\n", en);
                }
                fprintf(out, "\tstw %%g3, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tcmp %%g3, %%g2\n");
                fprintf(out, "\tbne %%icc, .L%u_s%u\n\tnop\n", func_id, l_fail);
                fprintf(out, "\tlduw [%%g1], %%g2\n");
                fprintf(out, "\tstw %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + 4);
                if (mask == 0xFFu) {
                    fprintf(out, "\tand %s, 255, %%g3\n", dn);
                    fprintf(out, "\tmov 255, %%g2\n");
                } else {
                    fprintf(out, "\tsllx %s, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n", dn);
                    fprintf(out, "\tsethi 64, %%g2\n\tsub %%g2, 1, %%g2\n");
                }
                fprintf(out, "\tsll %%g3, %%g4, %%g3\n");
                fprintf(out, "\tsll %%g2, %%g4, %%g2\n");
                fprintf(out, "\tlduw [%%fp+%d], %%g4\n", SPARC64_CONV_OFF + 4);
                fprintf(out, "\tandn %%g4, %%g2, %%g2\n");
                fprintf(out, "\tor %%g2, %%g3, %%g3\n");
                fprintf(out, "\tcas [%%g1], %%g4, %%g3\n");
                fprintf(out, "\tcmp %%g3, %%g4\n");
                fprintf(out, "\tbne %%icc, .L%u_s%u\n\tnop\n", func_id, l_retry);
                fprintf(out, "\tlduw [%%fp+%d], %s\n", SPARC64_CONV_OFF, old_n);
                fprintf(out, "\tba .L%u_s%u\n\tmov 1, %s\n", func_id, l_done, ok_n);
                fprintf(out, ".L%u_s%u:\n", func_id, l_fail);
                fprintf(out, "\tlduw [%%fp+%d], %s\n", SPARC64_CONV_OFF, old_n);
                fprintf(out, "\tmov 0, %s\n", ok_n);
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            fprintf(out, "\tmembar #LoadLoad | #LoadStore | #StoreLoad | #StoreStore\n");
            break;
        }

        case MI_T2_ADJ_SP: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            uint64_t al = (uint64_t)ins->ops[2].u.imm;
            if (al < 16u) al = 16u;
            uint64_t biased_out = (uint64_t)ins->aux_id;
            emit_li64_reg(out, "%g1", al - 1u);
            fprintf(out, "\tadd %s, %%g1, %%g2\n", sn);
            fprintf(out, "\tandn %%g2, %%g1, %%g2\n");
            if (al > 16u) {
                emit_li64_reg(out, "%g1", al);
                fprintf(out, "\tadd %%g2, %%g1, %%g2\n");
            }
            fprintf(out, "\tsub %%sp, %%g2, %%sp\n");
            if (fits_simm13((int64_t)biased_out)) {
                fprintf(out, "\tadd %%sp, %" PRIu64 ", %s\n", biased_out, dn);
            } else {
                emit_li64_reg(out, "%g1", biased_out);
                fprintf(out, "\tadd %%sp, %%g1, %s\n", dn);
            }
            if (al > 16u) {
                emit_li64_reg(out, "%g1", al - 1u);
                fprintf(out, "\tadd %s, %%g1, %s\n", dn, dn);
                fprintf(out, "\tandn %s, %%g1, %s\n", dn, dn);
            }
            break;
        }

        case MI_VA_START: {
            const char *ap = sparc64_reg_name(ins->ops[0].u.preg);
            int64_t va_off = ins->ops[1].u.imm;
            if (fits_simm13(va_off)) {
                fprintf(out, "\tadd %%fp, %" PRId64 ", %%g2\n", va_off);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)va_off);
                fprintf(out, "\tadd %%fp, %%g1, %%g2\n");
            }
            fprintf(out, "\tstx %%g2, [%s]\n", ap);
            break;
        }

        case MI_T2_TRAP:
            fprintf(out, "\tta 5\n");
            break;

        default:
            break;
    }
}

static bool sparc64_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)em->ctx;
    (void)target;
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static bool sparc64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const PirFunction *fn = mf->pir_fn;
    uint32_t func_id = mf->fn_index;

    pir_asm_emit_section_directive(out, mod, target, fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    fprintf(out, "\t.p2align 2\n");
    pir_asm_emit_linkage(out, target, fn->linkage, fn->name, sparc64_needs_sym_quote);
    fprintf(out, "\t.type %s, @function\n", fn->name);
    fprintf(out, "%s:\n", fn->name);

    Sparc64ConstPool pool;
    memset(&pool, 0, sizeof(pool));
    uint32_t lbl_seq = 0u;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        fprintf(out, ".L%u_b%u:\n", func_id, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            emit_inst_sparc64(out, target, func_id, &blk->insts.data[j], &pool, &lbl_seq);
        }
    }

    fprintf(out, "\t.size %s, .-%s\n\n", fn->name, fn->name);

    if (pool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < pool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lfc_%u_%u:\n", func_id, i);
            if (pool.widths[i] == 8u) {
                uint32_t hi = (uint32_t)(pool.vals[i] >> 32u);
                uint32_t lo = (uint32_t)(pool.vals[i] & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", hi, lo);
            } else {
                fprintf(out, "\t.word 0x%08" PRIx32 "\n", (uint32_t)(pool.vals[i] & 0xFFFFFFFFu));
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 3\n.Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t.xword .L%u_b%u\n", func_id, jt->targets[e]);
            }
        }
        fprintf(out, "\n");
    }

    free(pool.vals);
    free(pool.widths);
    return true;
}

static bool sparc64_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                 const PirTargetSpec *target) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, sparc64_needs_sym_quote);
}

static bool sparc64_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_sparc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)calloc(1u, sizeof(Sparc64AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = sparc64_emit_header;
    em->emit_function      = sparc64_emit_function;
    em->emit_globals       = sparc64_emit_globals;
    em->emit_module_footer = sparc64_emit_footer;
}

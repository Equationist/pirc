/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) GAS Assembly Emitter.
 *
 * Targets: sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu.
 */

#include "backend/backend.h"
#include "backend/asm_common.h"
#include "backend/isel_common.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define SPARC64_CONV_OFF 2039 /* %fp + 2047 - 8 */

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    PirConstPool    pool;
    uint32_t        lbl_seq;
    bool            need_branch_relax;
} Sparc64AsmCtx;

static uint32_t redir_blk(const Sparc64AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static bool fits_simm11(int64_t v) {
    return v >= -1024 && v <= 1023;
}

static const char *sp64_movcc_cond(MCond c) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "e",   [MCOND_NE] = "ne",  [MCOND_LT] = "l",   [MCOND_LE] = "le",
        [MCOND_GT] = "g",   [MCOND_GE] = "ge",  [MCOND_CC] = "cs",  [MCOND_LS] = "leu",
        [MCOND_HI] = "gu",  [MCOND_CS] = "cc"
    };
    return ((unsigned)c < 16u && CC[(unsigned)c]) ? CC[(unsigned)c] : "e";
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

static inline uint32_t sp64_pool_add(PirConstPool *cp, uint64_t val, uint8_t w) {
    return pir_const_pool_add(cp, val, w);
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

static void emit_sym_addr_reg(FILE *out, const char *reg, const char *sym) {
    fprintf(out, "\tsethi %%hi(%s), %s\n", sym, reg);
    fprintf(out, "\tor %s, %%lo(%s), %s\n", reg, sym, reg);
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

static const char *sp64_int_br(MCond c) {
    static const char *const BR[16] = {
        [MCOND_EQ] = "be",  [MCOND_NE] = "bne", [MCOND_LT] = "bl",   [MCOND_LE] = "ble",
        [MCOND_GT] = "bg",  [MCOND_GE] = "bge", [MCOND_CC] = "blu",  [MCOND_LS] = "bleu",
        [MCOND_HI] = "bgu", [MCOND_CS] = "bgeu"
    };
    return ((unsigned)c < 16u && BR[(unsigned)c]) ? BR[(unsigned)c] : "be";
}

static const char *sp64_fp_br(MCond c, uint32_t unord) {
    static const char *const ORD[16] = {
        [MCOND_EQ] = "fbe", [MCOND_NE] = "fblg", [MCOND_LT] = "fbl",
        [MCOND_LE] = "fble", [MCOND_GT] = "fbg", [MCOND_GE] = "fbge"
    };
    static const char *const UNORD[16] = {
        [MCOND_EQ] = "fbue", [MCOND_NE] = "fbne", [MCOND_LT] = "fbul",
        [MCOND_LE] = "fbule", [MCOND_GT] = "fbug", [MCOND_GE] = "fbuge"
    };
    if (c == MCOND_VC) return "fbo";
    if (c == MCOND_VS) return "fbu";
    const char *const *tbl = (unord != 0u) ? UNORD : ORD;
    return ((unsigned)c < 16u && tbl[(unsigned)c]) ? tbl[(unsigned)c] : (unord ? "fbue" : "fbe");
}

static void emit_bpcc_block(Sparc64AsmCtx *ctx, MCond mc, bool is_32,
                            uint32_t func_id, uint32_t tgt_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    const char *cc = is_32 ? "%icc" : "%xcc";
    if (!ctx->need_branch_relax) {
        fprintf(out, "\t%s %s, %sBB%u_%u\n\tnop\n",
                sp64_int_br(mc), cc, lp, func_id, tgt_blk);
    } else {
        uint32_t l_skip = ctx->lbl_seq++;
        fprintf(out, "\t%s %s, .L%u_s%u\n\tnop\n",
                sp64_int_br(pir_asm_invert_cond(mc)), cc, func_id, l_skip);
        fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, tgt_blk);
        fprintf(out, ".L%u_s%u:\n", func_id, l_skip);
    }
}

static void emit_fbpfcc_block(Sparc64AsmCtx *ctx, MCond mc, uint32_t unord,
                              uint32_t func_id, uint32_t tgt_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (!ctx->need_branch_relax) {
        fprintf(out, "\t%s %%fcc0, %sBB%u_%u\n\tnop\n",
                sp64_fp_br(mc, unord), lp, func_id, tgt_blk);
    } else {
        uint32_t l_skip = ctx->lbl_seq++;
        MCond inv_mc = pir_asm_invert_cond(mc);
        uint32_t inv_unord = (mc == MCOND_VC || mc == MCOND_VS) ? unord : (unord == 0u ? 1u : 0u);
        fprintf(out, "\t%s %%fcc0, .L%u_s%u\n\tnop\n",
                sp64_fp_br(inv_mc, inv_unord), func_id, l_skip);
        fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, tgt_blk);
        fprintf(out, ".L%u_s%u:\n", func_id, l_skip);
    }
}

static void emit_inst_sparc64(void *vctx, const MFunc *mf, const MInst *ins) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t func_id = mf->fn_index;
    PirConstPool *pool = &ctx->pool;
    uint32_t *lbl_seq = &ctx->lbl_seq;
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
                fputs("\tsethi %tle_hix22(", out);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\txor %s, %%tle_lox10(", dn, dn);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\tadd %%g7, %s, %s\n", dn, dn, dn);
                if (off != 0) {
                    if (fits_simm13(off)) fprintf(out, "\tadd %s, %" PRId64 ", %s\n", dn, off, dn);
                    else { emit_li64_reg(out, "%g1", (uint64_t)off); fprintf(out, "\tadd %s, %%g1, %s\n", dn, dn); }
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
            if (ins->op_count == 3u) {
                const char *rd  = sparc64_reg_name(ins->ops[0].u.preg);
                const char *rs1 = sparc64_reg_name(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    fprintf(out, "\tret\n\trestore %s, %" PRId64 ", %s\n",
                            rs1, ins->ops[2].u.imm, rd);
                } else {
                    fprintf(out, "\tret\n\trestore %s, %s, %s\n",
                            rs1, sparc64_reg_name(ins->ops[2].u.preg), rd);
                }
            } else {
                fprintf(out, "\tret\n\trestore\n");
            }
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
                const char *msb_mn = (ins->is_signed && ins->width < 8u) ? "ldsb" : "ldub";
                pir_asm_sparc_emit_mem_op(out, msb_mn, "%g2", br, imm, false);
                for (uint8_t k = 1u; k < ins->width; ++k) {
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + (int64_t)k, false);
                    fprintf(out, "\tsllx %%g2, 8, %%g2\n");
                    fprintf(out, "\tor %%g2, %%g3, %s\n", (k + 1u == ins->width) ? dn : "%g2");
                }
            } else {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                               : (ins->width == 4u) ? (ins->is_signed ? "ldsw" : "lduw")
                                                    : "ldx";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, mn, dn, br, imm, false);
            }
            break;
        }

        case MI_T2_ST: {
            MPReg sreg = ins->ops[0].u.preg;
            const char *sn = sparc64_reg_name(sreg);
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
                if (sreg == SPARC_G0) {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        pir_asm_sparc_emit_mem_op(out, "stb", "%g0", br, imm + (int64_t)k, true);
                    }
                } else {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        uint8_t sh = (uint8_t)((ins->width - 1u - k) * 8u);
                        if (sh > 0u) {
                            fprintf(out, "\tsrlx %s, %u, %%g2\n", sn, (unsigned)sh);
                            pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                        } else {
                            pir_asm_sparc_emit_mem_op(out, "stb", sn, br, imm + (int64_t)k, true);
                        }
                    }
                }
            } else {
                const char *mn = (ins->width == 1u) ? "stb"
                               : (ins->width == 2u) ? "sth"
                               : (ins->width == 4u) ? "stw" : "stx";
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, mn, sn, br, imm, true);
            }
            break;
        }

        case MI_T2_LD_IDX: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            bool is_fp = (ins->aux_id == 1u || d >= 32u);
            if (is_fp) {
                fprintf(out, "\t%s [%s+%s], %s\n",
                        (ins->width == 8u) ? "ldd" : "ld",
                        sparc64_reg_name(base), sparc64_reg_name(idx), sparc64_reg_name(d));
            } else {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldsb" : "ldub")
                               : (ins->width == 2u) ? (ins->is_signed ? "ldsh" : "lduh")
                               : (ins->width == 4u) ? (ins->is_signed ? "ldsw" : "lduw")
                                                    : "ldx";
                fprintf(out, "\t%s [%s+%s], %s\n", mn,
                        sparc64_reg_name(base), sparc64_reg_name(idx), sparc64_reg_name(d));
            }
            break;
        }

        case MI_T2_ST_IDX: {
            MPReg s    = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            bool is_fp = (ins->aux_id == 1u || s >= 32u);
            if (is_fp) {
                fprintf(out, "\t%s %s, [%s+%s]\n",
                        (ins->width == 8u) ? "std" : "st",
                        sparc64_reg_name(s), sparc64_reg_name(base), sparc64_reg_name(idx));
            } else {
                const char *mn = (ins->width == 1u) ? "stb"
                               : (ins->width == 2u) ? "sth"
                               : (ins->width == 4u) ? "stw" : "stx";
                fprintf(out, "\t%s %s, [%s+%s]\n", mn,
                        sparc64_reg_name(s), sparc64_reg_name(base), sparc64_reg_name(idx));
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
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g2", br, imm + (int64_t)k, false);
                    fprintf(out, "\tstb %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + (int)k);
                }
                fprintf(out, "\t%s [%%fp+%d], %s\n",
                        ins->width == 8u ? "ldd" : "ld", SPARC64_CONV_OFF, sparc64_reg_name(d));
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, ins->width == 8u ? "ldd" : "ld", sparc64_reg_name(d), br, imm, false);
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
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                }
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, ins->width == 8u ? "std" : "st", sparc64_reg_name(s), br, imm, true);
            }
            break;
        }

        case MI_T2_ADD:
        case MI_T2_AND: case MI_T2_OR:  case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_DIV: {
            bool is_32 = (ins->width == 4u);
            const char *mn = (ins->op == MI_T2_ADD) ? "add"
                           : (ins->op == MI_T2_AND) ? "and"
                           : (ins->op == MI_T2_OR)  ? "or"
                           : (ins->op == MI_T2_XOR) ? "xor"
                           : (ins->op == MI_T2_SHL) ? (is_32 ? "sll" : "sllx")
                           : (ins->op == MI_T2_LSR) ? (is_32 ? "srl" : "srlx")
                           : (ins->op == MI_T2_ASR) ? (is_32 ? "sra" : "srax")
                           : (ins->is_signed ? "sdivx" : "udivx");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc64_reg_name(ins->ops[1].u.preg),
                    sparc64_reg_name(ins->ops[2].u.preg),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_SUB: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc64_reg_name(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    fprintf(out, "\tsub %s, %" PRId64 ", %s\n", ln, imm, dn);
                } else {
                    emit_li64_reg(out, "%g1", (uint64_t)imm);
                    fprintf(out, "\tsub %s, %%g1, %s\n", ln, dn);
                }
            } else {
                fprintf(out, "\tsub %s, %s, %s\n", ln, sparc64_reg_name(ins->ops[2].u.preg), dn);
            }
            break;
        }

        case MI_T2_NEG:
            fprintf(out, "\tsub %%g0, %s, %s\n",
                    sparc64_reg_name(ins->ops[1].u.preg),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_MUL: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc64_reg_name(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    fprintf(out, "\tmulx %s, %" PRId64 ", %s\n", ln, imm, dn);
                } else {
                    emit_li64_reg(out, "%g1", (uint64_t)imm);
                    fprintf(out, "\tmulx %s, %%g1, %s\n", ln, dn);
                }
            } else {
                fprintf(out, "\tmulx %s, %s, %s\n", ln, sparc64_reg_name(ins->ops[2].u.preg), dn);
            }
            break;
        }

        case MI_T2_ADDI: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (ins->ops[0].u.preg != ins->ops[1].u.preg) fprintf(out, "\tmov %s, %s\n", sn, dn);
            } else if (fits_simm13(imm)) {
                fprintf(out, "\tadd %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)imm);
                fprintf(out, "\tadd %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            const char *mn = (ins->op == MI_T2_ANDI) ? "and"
                           : (ins->op == MI_T2_ORI)  ? "or" : "xor";
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc64_reg_name(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                fprintf(out, "\t%s %s, %" PRId64 ", %s\n", mn, sn, imm, dn);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)imm);
                fprintf(out, "\t%s %s, %%g1, %s\n", mn, sn, dn);
            }
            break;
        }

        case MI_T2_SHLI: {
            bool is_32 = (ins->width == 4u);
            fprintf(out, "\t%s %s, %u, %s\n", is_32 ? "sll" : "sllx",
                    sparc64_reg_name(ins->ops[1].u.preg),
                    (unsigned)(ins->ops[2].u.imm & (is_32 ? 31 : 63)),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_LSRI: {
            bool is_32 = (ins->width == 4u);
            fprintf(out, "\t%s %s, %u, %s\n", is_32 ? "srl" : "srlx",
                    sparc64_reg_name(ins->ops[1].u.preg),
                    (unsigned)(ins->ops[2].u.imm & (is_32 ? 31 : 63)),
                    sparc64_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_ASRI: {
            bool is_32 = (ins->width == 4u);
            fprintf(out, "\t%s %s, %u, %s\n", is_32 ? "sra" : "srax",
                    sparc64_reg_name(ins->ops[1].u.preg),
                    (unsigned)(ins->ops[2].u.imm & (is_32 ? 31 : 63)),
                    sparc64_reg_name(ins->ops[0].u.preg));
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
                } else if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                    fprintf(out, "\tmov %s, %s\n", sn, dn);
                }
            } else {
                if (ins->width == 1u) {
                    fprintf(out, "\tand %s, 255, %s\n", sn, dn);
                } else if (ins->width == 2u) {
                    fprintf(out, "\tsllx %s, 48, %s\n\tsrlx %s, 48, %s\n", sn, dn, dn, dn);
                } else if (ins->width == 4u) {
                    fprintf(out, "\tsrl %s, 0, %s\n", sn, dn);
                } else if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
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
            const char *cc = (ins->width == 4u) ? "%icc" : "%xcc";
            fprintf(out, "\tcmp %s, %s\n", an, bn);
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, "\tmov%s %s, 1, %s\n", sp64_movcc_cond(mc), cc, dn);
            break;
        }

        case MI_T2_CMPI_SET: {
            const char *dn = sparc64_reg_name(ins->ops[0].u.preg);
            const char *an = sparc64_reg_name(ins->ops[1].u.preg);
            int64_t imm    = ins->ops[2].u.imm;
            MCond mc       = ins->ops[3].u.cond;
            const char *cc = (ins->width == 4u) ? "%icc" : "%xcc";
            if (fits_simm13(imm)) {
                fprintf(out, "\tcmp %s, %" PRId64 "\n", an, imm);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)imm);
                fprintf(out, "\tcmp %s, %%g1\n", an);
            }
            fprintf(out, "\tmov 0, %s\n", dn);
            fprintf(out, "\tmov%s %s, 1, %s\n", sp64_movcc_cond(mc), cc, dn);
            break;
        }

        case MI_T2_SELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            const char *dn = sparc64_reg_name(d);
            const char *cn = sparc64_reg_name(ins->ops[1].u.preg);
            const char *tn = sparc64_reg_name(tv);
            const char *fn = sparc64_reg_name(fv);
            if (tv == fv) {
                if (d != tv) fprintf(out, "\tmov %s, %s\n", tn, dn);
                break;
            }
            fprintf(out, "\tandcc %s, 255, %%g0\n", cn);
            if (d == tv) {
                fprintf(out, "\tmove %%xcc, %s, %s\n", fn, dn);
            } else if (d == fv) {
                fprintf(out, "\tmovne %%xcc, %s, %s\n", tn, dn);
            } else {
                fprintf(out, "\tmov %s, %s\n", fn, dn);
                fprintf(out, "\tmovne %%xcc, %s, %s\n", tn, dn);
            }
            break;
        }

        case MI_T2_CMP_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            const char *dn = sparc64_reg_name(d);
            const char *ln = sparc64_reg_name(ins->ops[1].u.preg);
            MCond cc  = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            bool tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool fv_imm = (ins->ops[4].kind == MOP_IMM);
            int64_t tv_v = tv_imm ? ins->ops[3].u.imm : 0;
            int64_t fv_v = fv_imm ? ins->ops[4].u.imm : 0;
            MPReg tv_r = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg fv_r = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) emit_li64_reg(out, dn, (uint64_t)tv_v);
                else if (d != tv_r) fprintf(out, "\tmov %s, %s\n", sparc64_reg_name(tv_r), dn);
                break;
            }

            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = ins->ops[2].u.imm;
                if (fits_simm13(cimm)) {
                    fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, cimm);
                } else {
                    emit_li64_reg(out, "%g1", (uint64_t)cimm);
                    fprintf(out, "\tcmp %s, %%g1\n", ln);
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n", ln, sparc64_reg_name(ins->ops[2].u.preg));
            }

            const char *cc_str = (ins->width == 4u) ? "%icc" : "%xcc";
            if (!tv_imm && d == tv_r) {
                if (fv_imm) {
                    if (fits_simm11(fv_v)) {
                        fprintf(out, "\tmov%s %s, %" PRId64 ", %s\n", sp64_movcc_cond(inv), cc_str, fv_v, dn);
                    } else {
                        emit_li64_reg(out, "%g1", (uint64_t)fv_v);
                        fprintf(out, "\tmov%s %s, %%g1, %s\n", sp64_movcc_cond(inv), cc_str, dn);
                    }
                } else {
                    fprintf(out, "\tmov%s %s, %s, %s\n", sp64_movcc_cond(inv), cc_str, sparc64_reg_name(fv_r), dn);
                }
            } else if (!fv_imm && d == fv_r) {
                if (tv_imm) {
                    if (fits_simm11(tv_v)) {
                        fprintf(out, "\tmov%s %s, %" PRId64 ", %s\n", sp64_movcc_cond(cc), cc_str, tv_v, dn);
                    } else {
                        emit_li64_reg(out, "%g1", (uint64_t)tv_v);
                        fprintf(out, "\tmov%s %s, %%g1, %s\n", sp64_movcc_cond(cc), cc_str, dn);
                    }
                } else {
                    fprintf(out, "\tmov%s %s, %s, %s\n", sp64_movcc_cond(cc), cc_str, sparc64_reg_name(tv_r), dn);
                }
            } else {
                if (fv_imm) emit_li64_reg(out, dn, (uint64_t)fv_v);
                else        fprintf(out, "\tmov %s, %s\n", sparc64_reg_name(fv_r), dn);
                if (tv_imm) {
                    if (fits_simm11(tv_v)) {
                        fprintf(out, "\tmov%s %s, %" PRId64 ", %s\n", sp64_movcc_cond(cc), cc_str, tv_v, dn);
                    } else {
                        emit_li64_reg(out, "%g1", (uint64_t)tv_v);
                        fprintf(out, "\tmov%s %s, %%g1, %s\n", sp64_movcc_cond(cc), cc_str, dn);
                    }
                } else {
                    fprintf(out, "\tmov%s %s, %s, %s\n", sp64_movcc_cond(cc), cc_str, sparc64_reg_name(tv_r), dn);
                }
            }
            break;
        }

        case MI_T2_FSELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            const char *dn = sparc64_reg_name(d);
            const char *cn = sparc64_reg_name(ins->ops[1].u.preg);
            const char *tn = sparc64_reg_name(tv);
            const char *fn = sparc64_reg_name(fv);
            const char *fm = (ins->width == 8u) ? "fmovd" : "fmovs";
            if (tv == fv) {
                if (d != tv) fprintf(out, "\t%s %s, %s\n", fm, tn, dn);
                break;
            }
            fprintf(out, "\tandcc %s, 255, %%g0\n", cn);
            if (d == tv) {
                fprintf(out, "\t%se %%xcc, %s, %s\n", fm, fn, dn);
            } else if (d == fv) {
                fprintf(out, "\t%sne %%xcc, %s, %s\n", fm, tn, dn);
            } else {
                fprintf(out, "\t%s %s, %s\n", fm, fn, dn);
                fprintf(out, "\t%sne %%xcc, %s, %s\n", fm, tn, dn);
            }
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            uint32_t cid = sp64_pool_add(pool, (uint64_t)ins->ops[1].u.imm, ins->width);
            char sym[64];
            snprintf(sym, sizeof(sym), ".Lfc_%u_%u", func_id, cid);
            emit_sym_addr_reg(out, "%g1", sym);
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
            PirFptoiMode mode = (PirFptoiMode)ins->aux_id;
            if (src_d) fprintf(out, "\tfmovd %s, %%f30\n", sn);
            else       fprintf(out, "\tfstod %s, %%f30\n", sn);

            uint32_t l_done = (*lbl_seq)++, l_nan = (*lbl_seq)++, l_min = (*lbl_seq)++,
                     l_max  = (*lbl_seq)++, l_ok  = (*lbl_seq)++;

            if (mode != PIR_FPTOI_UNSAFE) {
                PirFptoiBounds b = pir_isel_fptoi_bounds(ins->is_signed, dw);
                uint32_t cmin = sp64_pool_add(pool, b.lo_f64_bits, 8u);
                uint32_t cmax = sp64_pool_add(pool, b.hi_f64_bits, 8u);
                char smin[64], smax[64];
                snprintf(smin, sizeof(smin), ".Lfc_%u_%u", func_id, cmin);
                snprintf(smax, sizeof(smax), ".Lfc_%u_%u", func_id, cmax);

                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f30\n");
                fprintf(out, "\tfbu %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_nan);

                emit_sym_addr_reg(out, "%g1", smin);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\t%s %%fcc0, .L%u_s%u\n\tnop\n", b.lo_use_lt ? "fbl" : "fble", func_id, l_min);

                emit_sym_addr_reg(out, "%g1", smax);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_max);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_ok);

                fprintf(out, ".L%u_s%u:\n", func_id, l_nan);
                if (mode == PIR_FPTOI_TRAP) {
                    fprintf(out, "\tta 5\n");
                } else {
                    fprintf(out, "\tmov 0, %s\n\tba .L%u_s%u\n\tnop\n", dn, func_id, l_done);
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_min);
                if (mode == PIR_FPTOI_TRAP) {
                    fprintf(out, "\tta 5\n");
                } else {
                    emit_li64_reg(out, dn, b.sat_min);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_max);
                if (mode == PIR_FPTOI_TRAP) {
                    fprintf(out, "\tta 5\n");
                } else {
                    emit_li64_reg(out, dn, b.sat_max);
                    fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_ok);
            }

            if (!ins->is_signed && dw == 8u) {
                uint32_t l_big = (*lbl_seq)++;
                uint32_t c2p63 = sp64_pool_add(pool, UINT64_C(0x43E0000000000000), 8u);
                char s63[64];
                snprintf(s63, sizeof(s63), ".Lfc_%u_%u", func_id, c2p63);
                emit_sym_addr_reg(out, "%g1", s63);
                fprintf(out, "\tldd [%%g1], %%f28\n");
                fprintf(out, "\tfcmpd %%fcc0, %%f30, %%f28\n");
                fprintf(out, "\tfbge %%fcc0, .L%u_s%u\n\tnop\n", func_id, l_big);

                fprintf(out, "\tfdtox %%f30, %%f30\n");
                fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                fprintf(out, "\tba .L%u_s%u\n\tnop\n", func_id, l_done);

                fprintf(out, ".L%u_s%u:\n", func_id, l_big);
                fprintf(out, "\tfsubd %%f30, %%f28, %%f30\n");
                fprintf(out, "\tfdtox %%f30, %%f30\n");
                fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
                fprintf(out, "\tmov 1, %%g1\n\tsllx %%g1, 63, %%g1\n");
                fprintf(out, "\txor %s, %%g1, %s\n", dn, dn);
            } else {
                fprintf(out, "\tfdtox %%f30, %%f30\n");
                fprintf(out, "\tstd %%f30, [%%fp+%d]\n", SPARC64_CONV_OFF);
                fprintf(out, "\tldx [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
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
            fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, redir_blk(ctx, ins->ops[0].u.block_id));
            break;

        case MI_T2_BC: {
            const char *an = sparc64_reg_name(ins->ops[0].u.preg);
            const char *bn = sparc64_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            fprintf(out, "\tcmp %s, %s\n", an, bn);
            emit_bpcc_block(ctx, mc, ins->width == 4u, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_BCI: {
            const char *an = sparc64_reg_name(ins->ops[0].u.preg);
            int64_t imm    = ins->ops[1].u.imm;
            MCond mc       = ins->ops[2].u.cond;
            if (fits_simm13(imm)) {
                fprintf(out, "\tcmp %s, %" PRId64 "\n", an, imm);
            } else {
                emit_li64_reg(out, "%g1", (uint64_t)imm);
                fprintf(out, "\tcmp %s, %%g1\n", an);
            }
            emit_bpcc_block(ctx, mc, ins->width == 4u, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_FBC: {
            const char *an = sparc64_reg_name(ins->ops[0].u.preg);
            const char *bn = sparc64_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            /* SPARCv9: no nop needed after fcmp before fb<cc>; delay-slot nop after fb<cc> kept. */
            fprintf(out, "\t%s %%fcc0, %s, %s\n", ins->width == 8u ? "fcmpd" : "fcmps", an, bn);
            emit_fbpfcc_block(ctx, mc, ins->aux_id, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, 0\n", sparc64_reg_name(ins->ops[0].u.preg));
            emit_bpcc_block(ctx, (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ,
                            ins->width == 4u, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_SWITCH_TBL: {
            const char *idx = sparc64_reg_name(ins->ops[0].u.preg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            char sym[64];
            snprintf(sym, sizeof(sym), ".Ljt_%u_%u", func_id, jtid);
            emit_sym_addr_reg(out, "%g1", sym);
            fprintf(out, "\tsllx %s, 3, %%g2\n", idx);
            fprintf(out, "\tldx [%%g1+%%g2], %%g1\n");
            fprintf(out, "\tjmp %%g1\n\tnop\n");
            break;
        }

        case MI_T2_CALL:
            fputs("\tcall ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
            fputs("\n\tnop\n", out);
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
                fprintf(out, "\tstw %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + 4);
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

        case MI_NOP:
            break;

        default:
            pir_asm_unexpected_op("sparc64", ins->op);
    }
}

static uint64_t sparc64_asm_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static void sparc64_asm_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u) {
                w = (ins->width == 8u) ? 4u : 8u;
            } else if (ins->op == MI_T2_FCVT_F2I && k == 1u) {
                w = ins->aux_width ? ins->aux_width : 8u;
            }
            uint64_t bits = sparc64_asm_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    /* Track implicit %g1..%g4 / %f28..%f31 / %sp / %fp / %o7 / %i7 usage across macros. */
    switch ((unsigned)ins->op) {
        case MI_T2_DIV:        case MI_T2_ATOMIC_RMW:
        case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL: case MI_T2_LOAD_IMM_FP:
        case MI_T2_PUSH:       case MI_T2_SYM_ADDR:   case MI_T2_CMP_SELECT:
        case MI_T2_CMPI_SET:   case MI_T2_BCI:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_LI: {
            uint64_t val = (uint64_t)ins->ops[1].u.imm;
            int64_t  sv  = (int64_t)val;
            if (!(fits_simm13(sv) || val <= 0xFFFFFFFFu || (sv >= -0x80000000LL && sv < 0))) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        }
        case MI_T2_ADJ_SP:
            rd |= (UINT64_C(1) << SPARC_SP);
            wr |= (UINT64_C(1) << SPARC_SP) | (UINT64_C(0xF) << 1u);
            break;
        case MI_VA_START:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            /* Uses [%fp+SPARC64_CONV_OFF] and clobbers %g1..%g4 and scratch FP pairs %f28..%f31. */
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(0xF) << 60u);
            break;
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SUB:  case MI_T2_MUL:
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                !fits_simm13(ins->ops[2].u.imm)) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            bool bad_disp  = (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                              !fits_simm13(ins->ops[2].u.imm));
            if (unaligned || bad_disp) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        }
        case MI_T2_CALL: case MI_T2_CALL_IND:
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(1) << SPARC_O7);
            break;
        case MI_T2_RET:
            rd |= (UINT64_C(1) << SPARC_I7) | (UINT64_C(1) << SPARC_FP_REG);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool sparc64_asm_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_LD:       case MI_T2_ST:       case MI_T2_VLD:      case MI_T2_VST:
        case MI_T2_LD_IDX:   case MI_T2_ST_IDX:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_LOAD_IMM_FP:
        case MI_T2_DMB:      case MI_VA_START:
            return true;
        default:
            return false;
    }
}

static bool sparc64_asm_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B:        case MI_T2_BC:        case MI_T2_BCI:
        case MI_T2_FBC:      case MI_T2_BR_Z:      case MI_T2_BR_NZ:
        case MI_T2_CALL:     case MI_T2_CALL_IND:  case MI_T2_RET:
        case MI_T2_TRAP:     case MI_T2_PUSH:      case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:     case MI_VA_START:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET:  case MI_T2_CMPI_SET:  case MI_T2_FCMP_SET:
        case MI_T2_SELECT:   case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

/* Returns true iff `ins` emits EXACTLY 1 SPARCv9 instruction and does NOT modify CC or %g1..%g4. */
static bool sparc64_is_single_ds_insn(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_LI: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) return false;
            uint64_t val = (uint64_t)ins->ops[1].u.imm;
            return fits_simm13((int64_t)val) ||
                   (val <= 0xFFFFFFFFu && (val & 0x3FFu) == 0u);
        }
        case MI_T2_ADD:  case MI_T2_AND:  case MI_T2_OR:   case MI_T2_XOR:  case MI_T2_NEG:
        case MI_T2_SHL:  case MI_T2_LSR:  case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            return true;
        case MI_T2_ADDI: {
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                return ins->ops[0].u.preg != ins->ops[1].u.preg;
            }
            return fits_simm13(imm);
        }
        case MI_T2_SUB:
        case MI_T2_MUL:
            return (ins->ops[2].kind == MOP_IMM) ? fits_simm13(ins->ops[2].u.imm) : true;
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
            return fits_simm13(ins->ops[2].u.imm);
        case MI_T2_EXT:
            if (ins->width == 4u) return true;
            if (!ins->is_signed && ins->width == 1u) return true;
            if (ins->width == 8u) return ins->ops[0].u.preg != ins->ops[1].u.preg;
            return false;
        case MI_T2_LD:
        case MI_T2_ST:
        case MI_T2_VLD:
        case MI_T2_VST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX:
            return true;
        case MI_T2_VMOV_F:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F:
            return true;
        default:
            return false;
    }
}

static bool sparc64_reg_dead_after(const MBlock *mb, uint32_t start_idx, MPReg reg) {
    if (reg >= 32u || reg <= 4u || reg == SPARC_SP || reg == SPARC_FP_REG ||
        reg == SPARC_O7 || reg == SPARC_I7) {
        return false;
    }
    uint64_t rbit = sparc64_asm_preg_bits(reg, 8u);
    for (uint32_t k = start_idx; k < mb->insts.len; ++k) {
        const MInst *ins = &mb->insts.data[k];
        if (ins->op == MI_NOP) continue;
        uint64_t rd = 0u, wr = 0u;
        sparc64_asm_rw_masks(ins, &rd, &wr);
        if ((rd & rbit) != 0u) return false;
        if (ins->is_call || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
            ins->op == MI_T2_B || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
            ins->op == MI_T2_FBC || ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
            ins->op == MI_T2_SWITCH_TBL || ins->op == MI_VA_START ||
            ins->op == MI_T2_PUSH || ins->op == MI_T2_ADJ_SP) {
            return false;
        }
        if ((wr & rbit) != 0u) return true;
    }
    return false;
}

static bool sparc64_is_idx_mem_pair(const MBlock *mb, uint32_t add_idx) {
    const MInst *a   = &mb->insts.data[add_idx];
    const MInst *mem = &mb->insts.data[add_idx + 1u];
    if (a->op != MI_T2_ADD || a->op_count < 3u) return false;
    if (mem->op != MI_T2_LD && mem->op != MI_T2_ST &&
        mem->op != MI_T2_VLD && mem->op != MI_T2_VST) {
        return false;
    }
    if (mem->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_PREG) return false;
    if (mem->ops[0].kind != MOP_PREG || mem->ops[1].kind != MOP_PREG || mem->ops[2].kind != MOP_IMM) return false;
    bool unaligned = (mem->aux_width > 0u && mem->aux_width < mem->width);
    if (unaligned || mem->ops[2].u.imm != 0) return false;
    MPReg tmp = a->ops[0].u.preg;
    if (tmp == SPARC_G0 || tmp >= 32u || a->ops[1].u.preg >= 32u || a->ops[2].u.preg >= 32u) return false;
    if (mem->ops[1].u.preg != tmp) return false;
    if (mem->op == MI_T2_ST && mem->ops[0].u.preg == tmp) return false;
    if (mem->op == MI_T2_LD && mem->ops[0].u.preg == tmp) return true;
    return sparc64_reg_dead_after(mb, add_idx + 2u, tmp);
}

static void sparc64_emit_idx_mem(FILE *out, const MInst *add, const MInst *mem) {
    const char *b1 = sparc64_reg_name(add->ops[1].u.preg);
    const char *b2 = sparc64_reg_name(add->ops[2].u.preg);
    const char *rn = sparc64_reg_name(mem->ops[0].u.preg);
    if (mem->op == MI_T2_LD) {
        const char *mn = (mem->width == 1u) ? (mem->is_signed ? "ldsb" : "ldub")
                       : (mem->width == 2u) ? (mem->is_signed ? "ldsh" : "lduh")
                       : (mem->width == 4u) ? (mem->is_signed ? "ldsw" : "lduw")
                                            : "ldx";
        fprintf(out, "\t%s [%s+%s], %s\n", mn, b1, b2, rn);
    } else if (mem->op == MI_T2_ST) {
        const char *mn = (mem->width == 1u) ? "stb"
                       : (mem->width == 2u) ? "sth"
                       : (mem->width == 4u) ? "stw" : "stx";
        fprintf(out, "\t%s %s, [%s+%s]\n", mn, rn, b1, b2);
    } else if (mem->op == MI_T2_VLD) {
        fprintf(out, "\t%s [%s+%s], %s\n", (mem->width == 8u) ? "ldd" : "ld", b1, b2, rn);
    } else {
        fprintf(out, "\t%s %s, [%s+%s]\n", (mem->width == 8u) ? "std" : "st", rn, b1, b2);
    }
}

static void sparc64_emit_blocks_opt(Sparc64AsmCtx *ctx, const PirModule *mod,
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

        /* Pre-scan: indexed load/store pairs and branch/call delay-slot fillings. */
        int32_t *ds_idx      = (int32_t *)malloc((size_t)n * sizeof(int32_t));
        uint8_t *ds_consumed = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_mem_src = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_mem_dst = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        if (!ds_idx || !ds_consumed || !idx_mem_src || !idx_mem_dst) abort();
        for (uint32_t j = 0u; j < n; ++j) ds_idx[j] = -1;

        for (uint32_t j = 0u; j + 1u < n; ++j) {
            if (sparc64_is_idx_mem_pair(mb, j)) {
                idx_mem_src[j]      = 1u;
                idx_mem_dst[j + 1u] = 1u;
                j++;
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue; /* Fallthrough elided */
            }
            bool is_br = (ins->op == MI_T2_B) ||
                         (!ctx->need_branch_relax &&
                          (ins->op == MI_T2_BC || ins->op == MI_T2_FBC ||
                           ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
                           (ins->op == MI_T2_BCI && fits_simm13(ins->ops[1].u.imm))));
            bool is_cl = (ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND);
            if (!is_br && !is_cl) continue;

            uint64_t br_rd = 0u, br_wr = 0u;
            sparc64_asm_rw_masks(ins, &br_rd, &br_wr);
            if (is_cl) {
                br_rd |= (UINT64_C(1) << SPARC_O7);
                br_wr |= (UINT64_C(1) << SPARC_O7);
            }

            /* Search backward up to 3 slots for a valid independent single-insn delay-slot filler. */
            for (uint32_t dist = 1u; dist <= 3u && j >= dist; ++dist) {
                uint32_t ci = j - dist;
                if (ds_consumed[ci] || idx_mem_src[ci] || idx_mem_dst[ci]) continue;
                const MInst *cand = &mb->insts.data[ci];
                if (cand->op == MI_NOP) continue;
                if (sparc64_asm_is_barrier(cand)) break;
                if (!sparc64_is_single_ds_insn(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                sparc64_asm_rw_masks(cand, &crd, &cwr);
                if ((cwr & (UINT64_C(1) << SPARC_SP)) != 0u) continue;
                if ((cwr & (UINT64_C(1) << SPARC_FP_REG)) != 0u) continue;
                if ((cwr & (UINT64_C(0xF) << 1u)) != 0u) continue;
                if ((crd & (UINT64_C(0xF) << 1u)) != 0u) continue;
                if ((cwr & br_rd) != 0u) continue;
                if (is_cl && ((crd & (UINT64_C(1) << SPARC_O7)) != 0u ||
                              (cwr & (UINT64_C(1) << SPARC_O7)) != 0u)) continue;

                bool ok = true;
                bool cand_mem = sparc64_asm_is_mem_op(cand);
                for (uint32_t m = ci + 1u; m < j; ++m) {
                    if (ds_consumed[m]) continue;
                    const MInst *mid = &mb->insts.data[m];
                    if (mid->op == MI_NOP) continue;
                    if (sparc64_asm_is_barrier(mid)) { ok = false; break; }
                    if (cand_mem && sparc64_asm_is_mem_op(mid)) { ok = false; break; }
                    uint64_t mrd = 0u, mwr = 0u;
                    sparc64_asm_rw_masks(mid, &mrd, &mwr);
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
            if (ds_consumed[j] || idx_mem_src[j]) continue;
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            if (idx_mem_dst[j]) {
                sparc64_emit_idx_mem(out, &mb->insts.data[j - 1u], ins);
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
                                sparc64_reg_name(ins->ops[0].u.preg),
                                sparc64_reg_name(ins->ops[1].u.preg));
                        fprintf(out, "\t%s %s, %sBB%u_%u\n",
                                sp64_int_br(ins->ops[2].u.cond),
                                (ins->width == 4u) ? "%icc" : "%xcc", lp, func_id,
                                redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_BCI:
                        fprintf(out, "\tcmp %s, %" PRId64 "\n",
                                sparc64_reg_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
                        fprintf(out, "\t%s %s, %sBB%u_%u\n",
                                sp64_int_br(ins->ops[2].u.cond),
                                (ins->width == 4u) ? "%icc" : "%xcc", lp, func_id,
                                redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_FBC:
                        fprintf(out, "\t%s %%fcc0, %s, %s\n",
                                ins->width == 8u ? "fcmpd" : "fcmps",
                                sparc64_reg_name(ins->ops[0].u.preg),
                                sparc64_reg_name(ins->ops[1].u.preg));
                        fprintf(out, "\t%s %%fcc0, %sBB%u_%u\n",
                                sp64_fp_br(ins->ops[2].u.cond, ins->aux_id), lp, func_id,
                                redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_BR_Z:
                        fprintf(out, "\tcmp %s, 0\n", sparc64_reg_name(ins->ops[0].u.preg));
                        fprintf(out, "\tbe %s, %sBB%u_%u\n",
                                (ins->width == 4u) ? "%icc" : "%xcc", lp, func_id,
                                redir_blk(ctx, ins->ops[1].u.block_id));
                        break;
                    case MI_T2_BR_NZ:
                        fprintf(out, "\tcmp %s, 0\n", sparc64_reg_name(ins->ops[0].u.preg));
                        fprintf(out, "\tbne %s, %sBB%u_%u\n",
                                (ins->width == 4u) ? "%icc" : "%xcc", lp, func_id,
                                redir_blk(ctx, ins->ops[1].u.block_id));
                        break;
                    case MI_T2_CALL:
                        fputs("\tcall ", out);
                        pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
                        fputc('\n', out);
                        break;
                    case MI_T2_CALL_IND:
                        fprintf(out, "\tcall %s\n", sparc64_reg_name(ins->ops[0].u.preg));
                        break;
                    default:
                        break;
                }
                emit_inst_sparc64(ctx, mf, ds);
                continue;
            }
            emit_inst_sparc64(ctx, mf, ins);
        }

        free(ds_idx);
        free(ds_consumed);
        free(idx_mem_src);
        free(idx_mem_dst);
    }
}

static bool sparc64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)em->ctx;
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

    /* Conservative word count estimate to decide whether BPcc/FBPfcc (±1 MiB) need relaxation */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            switch ((unsigned)blk->insts.data[j].op) {
                case MI_T2_ATOMIC_RMW: total_words += 44u; break;
                case MI_T2_ATOMIC_CAS: total_words += 48u; break;
                case MI_T2_FCVT_F2I:   total_words += 64u; break;
                case MI_T2_FCVT_I2F:   total_words += 20u; break;
                case MI_T2_LD:
                case MI_T2_ST:
                case MI_T2_VLD:
                case MI_T2_VST:        total_words += 32u; break;
                case MI_T2_ADJ_SP:     total_words += 24u; break;
                case MI_T2_LI:
                case MI_T2_CMP_SELECT: total_words += 16u; break;
                default:               total_words += 8u;  break;
            }
        }
    }
    ctx->need_branch_relax = (total_words > 200000u);

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_quote_leading_dot);

    sparc64_emit_blocks_opt(ctx, mod, mf, blk_redir, blk_skip);

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_quote_leading_dot);
    fputc('\n', out);

    if (ctx->pool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < ctx->pool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lfc_%u_%u:\n", func_id, i);
            if (ctx->pool.data[i].width == 8u) {
                uint32_t hi = (uint32_t)(ctx->pool.data[i].bits >> 32u);
                uint32_t lo = (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu);
                fprintf(out, "\t.word 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", hi, lo);
            } else {
                fprintf(out, "\t.word 0x%08" PRIx32 "\n", (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu));
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 3\n.Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t.xword %sBB%u_%u\n", lp, func_id, redir_blk(ctx, jt->targets[e]));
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

void pir_sparc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Sparc64AsmCtx *ctx = (Sparc64AsmCtx *)calloc(1u, sizeof(Sparc64AsmCtx));
    if (!ctx) abort();
    ctx->base.out         = out;
    ctx->base.target      = target;
    ctx->base.needs_quote = pir_asm_quote_leading_dot;

    em->ctx                = ctx;
    em->emit_module_header = pir_asm_std_emit_header;
    em->emit_function      = sparc64_emit_function;
    em->emit_globals       = pir_asm_std_emit_globals;
    em->emit_module_footer = pir_asm_std_emit_footer;
}

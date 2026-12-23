/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified SPARC32 (SPARCv8) + SPARC64 (SPARCv9) Big-Endian Assembly Emitter.
 *
 * Targets:
 *   32-bit: sparc-unknown-elf, sparcv8-unknown-elf, sparc-unknown-linux-gnu
 *   64-bit: sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu,
 *           sparc64-unknown-openbsd, sparc64-unknown-freebsd, sparc64-unknown-netbsd
 *
 * Register discipline:
 *   - %g0 = hardwired zero; %g1..%g4 = dedicated assembly temporaries.
 *   - %g7 = ELF thread pointer (TLS base on Linux/Unix).
 *   - %o0..%o5 = caller-saved; %o6 = %sp; %o7 = call link.
 *   - %l0..%l7, %i0..%i5 = window-saved; %i6 = %fp; %i7 = return link.
 *   - %f0..%f31 = FPU regs (%f26/%f28/%f30 on 32-bit, %f28/%f30 on 64-bit scratches).
 *   - Transfer slot: [%fp-8] on 32-bit; [%fp+2039] (%fp+2047-8) on 64-bit.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/sparc64/sparc_common.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    bool            is_64;
    const uint32_t *blk_redir;
    PirConstPool    pool;
    uint32_t        lbl_seq;
    bool            need_branch_relax;
} SparcAsmCtx;

static const char *sparc_reg_name(MPReg r) {
    static const char *const GP[32] = {
        "%g0", "%g1", "%g2", "%g3", "%g4", "%g5", "%g6", "%g7",
        "%o0", "%o1", "%o2", "%o3", "%o4", "%o5", "%sp", "%o7",
        "%l0", "%l1", "%l2", "%l3", "%l4", "%l5", "%l6", "%l7",
        "%i0", "%i1", "%i2", "%i3", "%i4", "%i5", "%fp", "%i7"
    };
    static const char *const FP[32] = {
        "%f0",  "%f1",  "%f2",  "%f3",  "%f4",  "%f5",  "%f6",  "%f7",
        "%f8",  "%f9",  "%f10", "%f11", "%f12", "%f13", "%f14", "%f15",
        "%f16", "%f17", "%f18", "%f19", "%f20", "%f21", "%f22", "%f23",
        "%f24", "%f25", "%f26", "%f27", "%f28", "%f29", "%f30", "%f31"
    };
    if (r < 32u) return GP[r];
    if (r < 64u) return FP[r - 32u];
    return "%g0";
}

static const char *sparc_fp_lo_name(MPReg r) {
    /* Odd register %f(2k+1) of double pair %f(2k):%f(2k+1). */
    return sparc_reg_name((MPReg)(r + 1u));
}

static uint32_t redir_blk(const SparcAsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static const char *sparc_int_br(MCond c) {
    switch (c) {
        case MCOND_EQ: return "be";
        case MCOND_NE: return "bne";
        case MCOND_LT: return "bl";
        case MCOND_LE: return "ble";
        case MCOND_GT: return "bg";
        case MCOND_GE: return "bge";
        case MCOND_CC: return "bcs";  /* unsigned <  (carry set / blu) */
        case MCOND_LS: return "bleu";
        case MCOND_HI: return "bgu";
        case MCOND_CS: return "bcc";  /* unsigned >= (carry clear / bgeu) */
        case MCOND_MI: return "bneg";
        case MCOND_PL: return "bpos";
        case MCOND_VS: return "bvs";
        case MCOND_VC: return "bvc";
        case MCOND_P:  return "ba";
        case MCOND_NP: return "bn";
    }
    return "be";
}

static const char *sparc64_mov_cc(MCond c) {
    switch (c) {
        case MCOND_EQ: return "move";
        case MCOND_NE: return "movne";
        case MCOND_LT: return "movl";
        case MCOND_LE: return "movle";
        case MCOND_GT: return "movg";
        case MCOND_GE: return "movge";
        case MCOND_CC: return "movcs";  /* unsigned <  */
        case MCOND_LS: return "movleu";
        case MCOND_HI: return "movgu";
        case MCOND_CS: return "movcc";  /* unsigned >= */
        case MCOND_MI: return "movneg";
        case MCOND_PL: return "movpos";
        case MCOND_VS: return "movvs";
        case MCOND_VC: return "movvc";
        case MCOND_P:  return "mova";
        case MCOND_NP: return "movn";
    }
    return "move";
}

static const char *sparc_fp_br(MCond c, uint32_t unord) {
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
            case MCOND_P:  case MCOND_NP: break;
        }
        return "fbue";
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
        case MCOND_P:  case MCOND_NP: break;
    }
    return "fbe";
}

static void emit_li(FILE *out, bool is_64, const char *rd, uint64_t val) {
    if (!is_64) {
        uint32_t u = (uint32_t)val;
        int32_t sv = (int32_t)u;
        if (sv >= -4096 && sv <= 4095) {
            fprintf(out, "\tmov %" PRId32 ", %s\n", sv, rd);
        } else {
            uint32_t hi = u >> 10u;
            uint32_t lo = u & 0x3FFu;
            fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, rd);
            if (lo != 0u) {
                fprintf(out, "\tor %s, %" PRIu32 ", %s\n", rd, lo, rd);
            }
        }
        return;
    }
    int64_t sv = (int64_t)val;
    if (sparc_fits_simm13(sv)) {
        fprintf(out, "\tmov %" PRId64 ", %s\n", sv, rd);
        return;
    }
    if (val <= 0xFFFFFFFFu) {
        uint32_t hi = (uint32_t)(val >> 10u);
        uint32_t lo = (uint32_t)(val & 0x3FFu);
        fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, rd);
        if (lo != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", rd, lo, rd);
        return;
    }
    if (sv >= -0x80000000LL && sv < 0) {
        uint32_t nval = (uint32_t)(~val);
        uint32_t hi = nval >> 10u;
        int32_t  lo = (int32_t)(val & 0x3FFu) - 1024;
        fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi, rd);
        fprintf(out, "\txor %s, %" PRId32 ", %s\n", rd, lo, rd);
        return;
    }
    const char *tmp = (strcmp(rd, "%g1") == 0) ? "%g2" : "%g1";
    uint32_t hi32 = (uint32_t)(val >> 32u);
    uint32_t lo32 = (uint32_t)(val & 0xFFFFFFFFu);
    fprintf(out, "\tsethi %" PRIu32 ", %s\n", hi32 >> 10u, tmp);
    if ((hi32 & 0x3FFu) != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", tmp, hi32 & 0x3FFu, tmp);
    fprintf(out, "\tsllx %s, 32, %s\n", tmp, tmp);
    fprintf(out, "\tsethi %" PRIu32 ", %s\n", lo32 >> 10u, rd);
    if ((lo32 & 0x3FFu) != 0u) fprintf(out, "\tor %s, %" PRIu32 ", %s\n", rd, lo32 & 0x3FFu, rd);
    fprintf(out, "\tor %s, %s, %s\n", rd, tmp, rd);
}

static const char *emit_addr_g1(FILE *out, bool is_64, MPReg base, int64_t disp, int64_t *out_imm) {
    if (sparc_fits_simm13(disp)) {
        *out_imm = disp;
        return sparc_reg_name(base);
    }
    emit_li(out, is_64, "%g1", (uint64_t)disp);
    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
    *out_imm = 0;
    return "%g1";
}

static const char *sparc_ld_mnem(uint8_t width, bool is_signed, bool is_64) {
    if (width == 1u) return is_signed ? "ldsb" : "ldub";
    if (width == 2u) return is_signed ? "ldsh" : "lduh";
    if (width == 4u) return is_64 ? (is_signed ? "ldsw" : "lduw") : "ld";
    return "ldx";
}

static const char *sparc_st_mnem(uint8_t width, bool is_64) {
    if (width == 1u) return "stb";
    if (width == 2u) return "sth";
    if (width == 4u) return is_64 ? "stw" : "st";
    return "stx";
}

static void emit_pool_addr_g1(FILE *out, const char *lp, uint32_t func_id, uint32_t cid) {
    fprintf(out, "\tsethi %%hi(%sfc_%u_%u), %%g1\n", lp, func_id, cid);
    fprintf(out, "\tor %%g1, %%lo(%sfc_%u_%u), %%g1\n", lp, func_id, cid);
}

static void emit_pool_load_f64(FILE *out, bool is_64, const char *lp,
                               uint32_t func_id, uint32_t cid, MPReg dst) {
    emit_pool_addr_g1(out, lp, func_id, cid);
    if (is_64) {
        fprintf(out, "\tldd [%%g1], %s\n", sparc_reg_name(dst));
    } else {
        fprintf(out, "\tld [%%g1], %s\n", sparc_reg_name(dst));
        fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(dst));
    }
}

static void emit_cond_br_target(SparcAsmCtx *ctx, uint32_t func_id, MCond cc,
                                bool is_fp, uint32_t fp_unord, const char *ccreg, uint32_t tgt_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    const char *mn = is_fp ? sparc_fp_br(cc, fp_unord) : sparc_int_br(cc);
    if (!ctx->is_64) {
        fprintf(out, "\t%s %sBB%u_%u\n\tnop\n", mn, lp, func_id, tgt_blk);
        return;
    }
    if (!ctx->need_branch_relax) {
        fprintf(out, "\t%s %s, %sBB%u_%u\n\tnop\n", mn, ccreg, lp, func_id, tgt_blk);
        return;
    }
    uint32_t skip = ctx->lbl_seq++;
    const char *inv = is_fp ? sparc_fp_br(pir_asm_invert_cond(cc), fp_unord ^ 1u)
                            : sparc_int_br(pir_asm_invert_cond(cc));
    fprintf(out, "\t%s %s, .L%u_br%u\n\tnop\n", inv, ccreg, func_id, skip);
    fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, tgt_blk);
    fprintf(out, ".L%u_br%u:\n", func_id, skip);
}

static void emit_inst_sparc(SparcAsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t func_id = mf->fn_index;
    bool is_64 = ctx->is_64;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            break;

        case MI_T2_LI:
            emit_li(out, is_64, sparc_reg_name(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
            break;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(s), sparc_reg_name(d));
            break;
        }

        case MI_T2_SYM_ADDR: {
            const char *dn  = sparc_reg_name(ins->ops[0].u.preg);
            const char *sym = ins->ops[1].u.sym.name;
            int64_t     off = ins->ops[1].u.sym.offset;
            if (ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os)) {
                fputs("\tsethi %tle_hix22(", out);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\txor %s, %%tle_lox10(", dn, dn);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                fprintf(out, "), %s\n\tadd %%g7, %s, %s\n", dn, dn, dn);
                if (off != 0) {
                    if (sparc_fits_simm13(off)) {
                        fprintf(out, "\tadd %s, %" PRId64 ", %s\n", dn, off, dn);
                    } else {
                        const char *tmp = (ins->ops[0].u.preg == SPARC_G(1u)) ? "%g2" : "%g1";
                        emit_li(out, is_64, tmp, (uint64_t)off);
                        fprintf(out, "\tadd %s, %s, %s\n", dn, tmp, dn);
                    }
                }
            } else {
                fputs("\tsethi %hi(", out);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                if (off != 0) fprintf(out, "%+" PRId64, off);
                fprintf(out, "), %s\n\tor %s, %%lo(", dn, dn);
                pir_asm_emit_sym(out, target, sym, NULL, pir_asm_quote_leading_dot);
                if (off != 0) fprintf(out, "%+" PRId64, off);
                fprintf(out, "), %s\n", dn);
            }
            break;
        }

        case MI_T2_PUSH: {
            int64_t neg_fsz = ins->ops[0].u.imm;
            if (sparc_fits_simm13(neg_fsz)) {
                fprintf(out, "\tsave %%sp, %" PRId64 ", %%sp\n", neg_fsz);
            } else {
                emit_li(out, is_64, "%g1", (uint64_t)neg_fsz);
                fprintf(out, "\tsave %%sp, %%g1, %%sp\n");
            }
            break;
        }

        case MI_T2_RET: {
            const char *ret_mn = (!is_64 && ins->aux_id == 1u) ? "jmp %i7+12" : "ret";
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

        case MI_T2_LD: {
            const char *dn   = sparc_reg_name(ins->ops[0].u.preg);
            MPReg       base = ins->ops[1].u.preg;
            int64_t     disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li(out, is_64, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                const char *msb = (ins->is_signed && ins->width < (is_64 ? 8u : 4u)) ? "ldsb" : "ldub";
                pir_asm_sparc_emit_mem_op(out, msb, "%g2", br, imm, false);
                for (uint8_t k = 1u; k < ins->width; ++k) {
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g3", br, imm + (int64_t)k, false);
                    fprintf(out, "\t%s %%g2, 8, %%g2\n", is_64 ? "sllx" : "sll");
                    fprintf(out, "\tor %%g2, %%g3, %s\n", (k + 1u == ins->width) ? dn : "%g2");
                }
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, sparc_ld_mnem(ins->width, ins->is_signed, is_64),
                                          dn, br, imm, false);
            }
            break;
        }

        case MI_T2_ST: {
            MPReg       sreg = ins->ops[0].u.preg;
            const char *sn   = sparc_reg_name(sreg);
            MPReg       base = ins->ops[1].u.preg;
            int64_t     disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li(out, is_64, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                if (sreg == SPARC_G0) {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        pir_asm_sparc_emit_mem_op(out, "stb", "%g0", br, imm + (int64_t)k, true);
                    }
                } else {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        uint32_t sh = (uint32_t)(ins->width - 1u - k) * 8u;
                        if (sh > 0u) {
                            fprintf(out, "\t%s %s, %u, %%g2\n", is_64 ? "srlx" : "srl", sn, sh);
                            pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                        } else {
                            pir_asm_sparc_emit_mem_op(out, "stb", sn, br, imm + (int64_t)k, true);
                        }
                    }
                }
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, sparc_st_mnem(ins->width, is_64), sn, br, imm, true);
            }
            break;
        }

        case MI_T2_LD_IDX: {
            MPReg       d    = ins->ops[0].u.preg;
            const char *bn   = sparc_reg_name(ins->ops[1].u.preg);
            const char *in   = sparc_reg_name(ins->ops[2].u.preg);
            bool        is_fp = (ins->aux_id == 1u || d >= 32u);
            if (is_fp) {
                if (!is_64 && ins->width == 8u) {
                    fprintf(out, "\tadd %s, %s, %%g1\n", bn, in);
                    fprintf(out, "\tld [%%g1], %s\n", sparc_reg_name(d));
                    fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(d));
                } else {
                    fprintf(out, "\t%s [%s+%s], %s\n",
                            (is_64 && ins->width == 8u) ? "ldd" : "ld", bn, in, sparc_reg_name(d));
                }
            } else {
                fprintf(out, "\t%s [%s+%s], %s\n",
                        sparc_ld_mnem(ins->width, ins->is_signed, is_64), bn, in, sparc_reg_name(d));
            }
            break;
        }

        case MI_T2_ST_IDX: {
            MPReg       s    = ins->ops[0].u.preg;
            const char *bn   = sparc_reg_name(ins->ops[1].u.preg);
            const char *in   = sparc_reg_name(ins->ops[2].u.preg);
            bool        is_fp = (ins->aux_id == 1u || s >= 32u);
            if (is_fp) {
                if (!is_64 && ins->width == 8u) {
                    fprintf(out, "\tadd %s, %s, %%g1\n", bn, in);
                    fprintf(out, "\tst %s, [%%g1]\n", sparc_reg_name(s));
                    fprintf(out, "\tst %s, [%%g1+4]\n", sparc_fp_lo_name(s));
                } else {
                    fprintf(out, "\t%s %s, [%s+%s]\n",
                            (is_64 && ins->width == 8u) ? "std" : "st", sparc_reg_name(s), bn, in);
                }
            } else {
                fprintf(out, "\t%s %s, [%s+%s]\n",
                        sparc_st_mnem(ins->width, is_64), sparc_reg_name(s), bn, in);
            }
            break;
        }

        case MI_T2_VLD: {
            MPReg   d    = ins->ops[0].u.preg;
            MPReg   base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = is_64 ? (ins->aux_width > 0u && ins->aux_width < ins->width)
                                   : (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li(out, is_64, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                int64_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g2", br, imm + (int64_t)k, false);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", "%fp", conv + (int64_t)k, true);
                }
                if (is_64) {
                    pir_asm_sparc_emit_mem_op(out, ins->width == 8u ? "ldd" : "ld",
                                              sparc_reg_name(d), "%fp", conv, false);
                } else {
                    pir_asm_sparc_emit_mem_op(out, "ld", sparc_reg_name(d), "%fp", conv, false);
                    if (ins->width == 8u) {
                        pir_asm_sparc_emit_mem_op(out, "ld", sparc_fp_lo_name(d), "%fp", conv + 4, false);
                    }
                }
            } else if (!is_64 && ins->width == 8u) {
                /* SPARCv8: always use two 32-bit loads so 4-byte-aligned f64 never faults. */
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, false, base, disp, &imm);
                if (!sparc_fits_simm13(imm + 4)) {
                    emit_li(out, false, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, "ld", sparc_reg_name(d), br, imm, false);
                pir_asm_sparc_emit_mem_op(out, "ld", sparc_fp_lo_name(d), br, imm + 4, false);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, (is_64 && ins->width == 8u) ? "ldd" : "ld",
                                          sparc_reg_name(d), br, imm, false);
            }
            break;
        }

        case MI_T2_VST: {
            MPReg   s    = ins->ops[0].u.preg;
            MPReg   base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool unaligned = is_64 ? (ins->aux_width > 0u && ins->aux_width < ins->width)
                                   : (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                int64_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
                if (is_64) {
                    pir_asm_sparc_emit_mem_op(out, ins->width == 8u ? "std" : "st",
                                              sparc_reg_name(s), "%fp", conv, true);
                } else {
                    pir_asm_sparc_emit_mem_op(out, "st", sparc_reg_name(s), "%fp", conv, true);
                    if (ins->width == 8u) {
                        pir_asm_sparc_emit_mem_op(out, "st", sparc_fp_lo_name(s), "%fp", conv + 4, true);
                    }
                }
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    emit_li(out, is_64, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    pir_asm_sparc_emit_mem_op(out, "ldub", "%g2", "%fp", conv + (int64_t)k, false);
                    pir_asm_sparc_emit_mem_op(out, "stb", "%g2", br, imm + (int64_t)k, true);
                }
            } else if (!is_64 && ins->width == 8u) {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, false, base, disp, &imm);
                if (!sparc_fits_simm13(imm + 4)) {
                    emit_li(out, false, "%g1", (uint64_t)disp);
                    fprintf(out, "\tadd %s, %%g1, %%g1\n", sparc_reg_name(base));
                    br = "%g1"; imm = 0;
                }
                pir_asm_sparc_emit_mem_op(out, "st", sparc_reg_name(s), br, imm, true);
                pir_asm_sparc_emit_mem_op(out, "st", sparc_fp_lo_name(s), br, imm + 4, true);
            } else {
                int64_t imm = 0;
                const char *br = emit_addr_g1(out, is_64, base, disp, &imm);
                pir_asm_sparc_emit_mem_op(out, (is_64 && ins->width == 8u) ? "std" : "st",
                                          sparc_reg_name(s), br, imm, true);
            }
            break;
        }

        case MI_T2_ADD: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            const char *mn = (ins->op == MI_T2_ADD) ? "add"
                           : (ins->op == MI_T2_AND) ? "and"
                           : (ins->op == MI_T2_OR)  ? "or" : "xor";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_SUB:
        case MI_T2_MUL: {
            const char *mn = (ins->op == MI_T2_SUB) ? "sub" : (is_64 ? "mulx" : "smul");
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(imm)) {
                    fprintf(out, "\t%s %s, %" PRId64 ", %s\n", mn, ln, imm, dn);
                } else {
                    emit_li(out, is_64, "%g1", (uint64_t)imm);
                    fprintf(out, "\t%s %s, %%g1, %s\n", mn, ln, dn);
                }
            } else {
                fprintf(out, "\t%s %s, %s, %s\n", mn, ln, sparc_reg_name(ins->ops[2].u.preg), dn);
            }
            break;
        }

        case MI_T2_NEG:
            fprintf(out, "\tsub %%g0, %s, %s\n",
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_MUL_WIDE:
            fprintf(out, "\t%s %s, %s, %s\n",
                    ins->is_signed ? "smul" : "umul",
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[3].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\trd %%y, %s\n", sparc_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_DIV: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            const char *rn = sparc_reg_name(ins->ops[2].u.preg);
            if (is_64) {
                fprintf(out, "\t%s %s, %s, %s\n", ins->is_signed ? "sdivx" : "udivx", ln, rn, dn);
            } else if (ins->is_signed) {
                fprintf(out, "\tsra %s, 31, %%g1\n\twr %%g0, %%g1, %%y\n\tnop\n\tnop\n\tnop\n", ln);
                fprintf(out, "\tsdiv %s, %s, %s\n", ln, rn, dn);
            } else {
                fprintf(out, "\twr %%g0, %%g0, %%y\n\tnop\n\tnop\n\tnop\n");
                fprintf(out, "\tudiv %s, %s, %s\n", ln, rn, dn);
            }
            break;
        }

        case MI_T2_ADDI: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
            if (imm == 0) {
                if (ins->ops[0].u.preg != ins->ops[1].u.preg) fprintf(out, "\tmov %s, %s\n", sn, dn);
            } else if (sparc_fits_simm13(imm)) {
                fprintf(out, "\tadd %s, %" PRId64 ", %s\n", sn, imm, dn);
            } else {
                emit_li(out, is_64, "%g1", (uint64_t)imm);
                fprintf(out, "\tadd %s, %%g1, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            const char *mn = (ins->op == MI_T2_ANDI) ? "and"
                           : (ins->op == MI_T2_ORI)  ? "or" : "xor";
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
            if (sparc_fits_simm13(imm)) {
                fprintf(out, "\t%s %s, %" PRId64 ", %s\n", mn, sn, imm, dn);
            } else {
                emit_li(out, is_64, "%g1", (uint64_t)imm);
                fprintf(out, "\t%s %s, %%g1, %s\n", mn, sn, dn);
            }
            break;
        }

        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR: {
            bool s64 = is_64 && (ins->width != 4u);
            const char *mn = (ins->op == MI_T2_SHL) ? (s64 ? "sllx" : "sll")
                           : (ins->op == MI_T2_LSR) ? (s64 ? "srlx" : "srl")
                                                    : (s64 ? "srax" : "sra");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            bool s64 = is_64 && (ins->width != 4u);
            const char *mn = (ins->op == MI_T2_SHLI) ? (s64 ? "sllx" : "sll")
                           : (ins->op == MI_T2_LSRI) ? (s64 ? "srlx" : "srl")
                                                     : (s64 ? "srax" : "sra");
            fprintf(out, "\t%s %s, %u, %s\n", mn,
                    sparc_reg_name(ins->ops[1].u.preg),
                    (unsigned)(ins->ops[2].u.imm & (s64 ? 63 : 31)),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_EXT: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            if (!is_64) {
                if (ins->width == 1u) {
                    if (ins->is_signed) fprintf(out, "\tsll %s, 24, %s\n\tsra %s, 24, %s\n", sn, dn, dn, dn);
                    else                fprintf(out, "\tand %s, 255, %s\n", sn, dn);
                } else if (ins->width == 2u) {
                    fprintf(out, "\tsll %s, 16, %s\n\t%s %s, 16, %s\n",
                            sn, dn, ins->is_signed ? "sra" : "srl", dn, dn);
                } else if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                    fprintf(out, "\tmov %s, %s\n", sn, dn);
                }
            } else if (ins->is_signed) {
                if (ins->width == 1u)      fprintf(out, "\tsllx %s, 56, %s\n\tsrax %s, 56, %s\n", sn, dn, dn, dn);
                else if (ins->width == 2u) fprintf(out, "\tsllx %s, 48, %s\n\tsrax %s, 48, %s\n", sn, dn, dn, dn);
                else if (ins->width == 4u) fprintf(out, "\tsra %s, 0, %s\n", sn, dn);
                else if (ins->ops[0].u.preg != ins->ops[1].u.preg) fprintf(out, "\tmov %s, %s\n", sn, dn);
            } else {
                if (ins->width == 1u)      fprintf(out, "\tand %s, 255, %s\n", sn, dn);
                else if (ins->width == 2u) fprintf(out, "\tsllx %s, 48, %s\n\tsrlx %s, 48, %s\n", sn, dn, dn, dn);
                else if (ins->width == 4u) fprintf(out, "\tsrl %s, 0, %s\n", sn, dn);
                else if (ins->ops[0].u.preg != ins->ops[1].u.preg) fprintf(out, "\tmov %s, %s\n", sn, dn);
            }
            break;
        }

        case MI_T2_CMP_SET:
        case MI_T2_CMPI_SET: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *ln = sparc_reg_name(ins->ops[1].u.preg);
            MCond cc = ins->ops[3].u.cond;
            if (ins->op == MI_T2_CMP_SET) {
                fprintf(out, "\tcmp %s, %s\n", ln, sparc_reg_name(ins->ops[2].u.preg));
            } else {
                int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(imm)) {
                    fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, imm);
                } else {
                    emit_li(out, is_64, "%g1", (uint64_t)imm);
                    fprintf(out, "\tcmp %s, %%g1\n", ln);
                }
            }
            if (is_64) {
                fprintf(out, "\tmov 0, %s\n", dn);
                fprintf(out, "\t%s %s, 1, %s\n",
                        sparc64_mov_cc(cc), (ins->width == 4u) ? "%icc" : "%xcc", dn);
            } else {
                uint32_t l_done = ctx->lbl_seq++;
                fprintf(out, "\t%s .L%u_s%u\n\tmov 1, %s\n\tmov 0, %s\n.L%u_s%u:\n",
                        sparc_int_br(cc), func_id, l_done, dn, dn, func_id, l_done);
            }
            break;
        }

        case MI_T2_SELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (tv == fv) {
                if (d != tv) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                break;
            }
            if (is_64) {
                fprintf(out, "\tandcc %s, 255, %%g0\n", sparc_reg_name(c));
                if (d == tv) {
                    fprintf(out, "\tmove %%xcc, %s, %s\n", sparc_reg_name(fv), sparc_reg_name(d));
                } else if (d == fv) {
                    fprintf(out, "\tmovne %%xcc, %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                } else {
                    fprintf(out, "\tmov %s, %s\n\tmovne %%xcc, %s, %s\n",
                            sparc_reg_name(fv), sparc_reg_name(d),
                            sparc_reg_name(tv), sparc_reg_name(d));
                }
            } else {
                uint32_t l_done = ctx->lbl_seq++;
                fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(c));
                if (d == tv) {
                    fprintf(out, "\tbne .L%u_s%u\n\tnop\n\tmov %s, %s\n",
                            func_id, l_done, sparc_reg_name(fv), sparc_reg_name(d));
                } else if (d == fv) {
                    fprintf(out, "\tbe .L%u_s%u\n\tnop\n\tmov %s, %s\n",
                            func_id, l_done, sparc_reg_name(tv), sparc_reg_name(d));
                } else {
                    fprintf(out, "\tbne .L%u_s%u\n\tmov %s, %s\n\tmov %s, %s\n",
                            func_id, l_done, sparc_reg_name(tv), sparc_reg_name(d),
                            sparc_reg_name(fv), sparc_reg_name(d));
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            break;
        }

        case MI_T2_CMP_SELECT: {
            MPReg       d      = ins->ops[0].u.preg;
            const char *dn     = sparc_reg_name(d);
            const char *ln     = sparc_reg_name(ins->ops[1].u.preg);
            MCond       cc     = (MCond)ins->aux_id;
            MCond       inv    = pir_asm_invert_cond(cc);
            bool        tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool        fv_imm = (ins->ops[4].kind == MOP_IMM);
            int64_t     tv_v   = tv_imm ? sparc_imm_for_mode(ins->ops[3].u.imm, is_64) : 0;
            int64_t     fv_v   = fv_imm ? sparc_imm_for_mode(ins->ops[4].u.imm, is_64) : 0;
            MPReg       tv_r   = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg       fv_r   = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) emit_li(out, is_64, dn, (uint64_t)tv_v);
                else if (d != tv_r) fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
                break;
            }
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(cimm)) {
                    fprintf(out, "\tcmp %s, %" PRId64 "\n", ln, cimm);
                } else {
                    emit_li(out, is_64, "%g1", (uint64_t)cimm);
                    fprintf(out, "\tcmp %s, %%g1\n", ln);
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n", ln, sparc_reg_name(ins->ops[2].u.preg));
            }
            if (is_64) {
                const char *ccreg = (ins->width == 4u) ? "%icc" : "%xcc";
                if (!tv_imm && d == tv_r) {
                    if (fv_imm) {
                        if (sparc_fits_simm11(fv_v)) fprintf(out, "\t%s %s, %" PRId64 ", %s\n", sparc64_mov_cc(inv), ccreg, fv_v, dn);
                        else { emit_li(out, true, "%g1", (uint64_t)fv_v); fprintf(out, "\t%s %s, %%g1, %s\n", sparc64_mov_cc(inv), ccreg, dn); }
                    } else {
                        fprintf(out, "\t%s %s, %s, %s\n", sparc64_mov_cc(inv), ccreg, sparc_reg_name(fv_r), dn);
                    }
                } else if (!fv_imm && d == fv_r) {
                    if (tv_imm) {
                        if (sparc_fits_simm11(tv_v)) fprintf(out, "\t%s %s, %" PRId64 ", %s\n", sparc64_mov_cc(cc), ccreg, tv_v, dn);
                        else { emit_li(out, true, "%g1", (uint64_t)tv_v); fprintf(out, "\t%s %s, %%g1, %s\n", sparc64_mov_cc(cc), ccreg, dn); }
                    } else {
                        fprintf(out, "\t%s %s, %s, %s\n", sparc64_mov_cc(cc), ccreg, sparc_reg_name(tv_r), dn);
                    }
                } else {
                    if (fv_imm) emit_li(out, true, dn, (uint64_t)fv_v);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
                    if (tv_imm) {
                        if (sparc_fits_simm11(tv_v)) fprintf(out, "\t%s %s, %" PRId64 ", %s\n", sparc64_mov_cc(cc), ccreg, tv_v, dn);
                        else { emit_li(out, true, "%g1", (uint64_t)tv_v); fprintf(out, "\t%s %s, %%g1, %s\n", sparc64_mov_cc(cc), ccreg, dn); }
                    } else {
                        fprintf(out, "\t%s %s, %s, %s\n", sparc64_mov_cc(cc), ccreg, sparc_reg_name(tv_r), dn);
                    }
                }
            } else {
                uint32_t l_done = ctx->lbl_seq++;
                if (!tv_imm && d == tv_r) {
                    fprintf(out, "\t%s .L%u_s%u\n\tnop\n", sparc_int_br(cc), func_id, l_done);
                    if (fv_imm) emit_li(out, false, dn, (uint64_t)fv_v);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
                } else if (!fv_imm && d == fv_r) {
                    fprintf(out, "\t%s .L%u_s%u\n\tnop\n", sparc_int_br(inv), func_id, l_done);
                    if (tv_imm) emit_li(out, false, dn, (uint64_t)tv_v);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
                } else if (!tv_imm || sparc_fits_simm13(tv_v)) {
                    fprintf(out, "\t%s .L%u_s%u\n", sparc_int_br(cc), func_id, l_done);
                    if (tv_imm) fprintf(out, "\tmov %" PRId64 ", %s\n", tv_v, dn);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(tv_r), dn);
                    if (fv_imm) emit_li(out, false, dn, (uint64_t)fv_v);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
                } else {
                    if (fv_imm) emit_li(out, false, dn, (uint64_t)fv_v);
                    else        fprintf(out, "\tmov %s, %s\n", sparc_reg_name(fv_r), dn);
                    fprintf(out, "\t%s .L%u_s%u\n\tnop\n", sparc_int_br(inv), func_id, l_done);
                    emit_li(out, false, dn, (uint64_t)tv_v);
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            break;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (is_64) {
                const char *fmov = (ins->width == 8u) ? "fmovd" : "fmovs";
                if (tv == fv) {
                    if (d != tv) fprintf(out, "\t%s %s, %s\n", fmov, sparc_reg_name(tv), sparc_reg_name(d));
                    break;
                }
                fprintf(out, "\tandcc %s, 255, %%g0\n", sparc_reg_name(c));
                if (d == tv) {
                    fprintf(out, "\t%se %%xcc, %s, %s\n", fmov, sparc_reg_name(fv), sparc_reg_name(d));
                } else if (d == fv) {
                    fprintf(out, "\t%sne %%xcc, %s, %s\n", fmov, sparc_reg_name(tv), sparc_reg_name(d));
                } else {
                    fprintf(out, "\t%s %s, %s\n\t%sne %%xcc, %s, %s\n",
                            fmov, sparc_reg_name(fv), sparc_reg_name(d),
                            fmov, sparc_reg_name(tv), sparc_reg_name(d));
                }
            } else {
                if (tv == fv) {
                    if (d != tv) {
                        fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(tv), sparc_reg_name(d));
                        if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
                    }
                    break;
                }
                uint32_t l_done = ctx->lbl_seq++;
                fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(c));
                if (d == tv) {
                    fprintf(out, "\tbne .L%u_s%u\n\tnop\n\tfmovs %s, %s\n",
                            func_id, l_done, sparc_reg_name(fv), sparc_reg_name(d));
                    if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(fv), sparc_fp_lo_name(d));
                } else if (d == fv) {
                    fprintf(out, "\tbe .L%u_s%u\n\tnop\n\tfmovs %s, %s\n",
                            func_id, l_done, sparc_reg_name(tv), sparc_reg_name(d));
                    if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
                } else if (ins->width != 8u) {
                    fprintf(out, "\tbne .L%u_s%u\n\tfmovs %s, %s\n\tfmovs %s, %s\n",
                            func_id, l_done, sparc_reg_name(tv), sparc_reg_name(d),
                            sparc_reg_name(fv), sparc_reg_name(d));
                } else {
                    uint32_t l_true = ctx->lbl_seq++;
                    fprintf(out, "\tbne .L%u_s%u\n\tfmovs %s, %s\n\tfmovs %s, %s\n",
                            func_id, l_true, sparc_reg_name(tv), sparc_reg_name(d),
                            sparc_reg_name(fv), sparc_reg_name(d));
                    fprintf(out, "\tba .L%u_s%u\n\tfmovs %s, %s\n.L%u_s%u:\n\tfmovs %s, %s\n",
                            func_id, l_done, sparc_fp_lo_name(fv), sparc_fp_lo_name(d),
                            func_id, l_true, sparc_fp_lo_name(tv), sparc_fp_lo_name(d));
                }
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint8_t w = (ins->width == 8u) ? 8u : 4u;
            uint32_t cid = pir_const_pool_add(&ctx->pool, (uint64_t)ins->ops[1].u.imm, w);
            emit_pool_addr_g1(out, lp, func_id, cid);
            if (is_64) {
                fprintf(out, "\t%s [%%g1], %s\n", (w == 8u) ? "ldd" : "ld", sparc_reg_name(d));
            } else {
                fprintf(out, "\tld [%%g1], %s\n", sparc_reg_name(d));
                if (w == 8u) fprintf(out, "\tld [%%g1+4], %s\n", sparc_fp_lo_name(d));
            }
            break;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                if (is_64) {
                    fprintf(out, "\t%s %s, %s\n",
                            (ins->width == 8u) ? "fmovd" : "fmovs",
                            sparc_reg_name(s), sparc_reg_name(d));
                } else {
                    fprintf(out, "\tfmovs %s, %s\n", sparc_reg_name(s), sparc_reg_name(d));
                    if (ins->width == 8u) fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(s), sparc_fp_lo_name(d));
                }
            }
            break;
        }

        case MI_T2_VMOV_S2G:
            if (is_64) {
                fprintf(out, "\t%s %s, [%%fp+%d]\n", (ins->width == 8u) ? "std" : "st",
                        sparc_reg_name(ins->ops[1].u.preg), SPARC64_CONV_OFF);
                fprintf(out, "\t%s [%%fp+%d], %s\n", (ins->width == 8u) ? "ldx" : "lduw",
                        SPARC64_CONV_OFF, sparc_reg_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n",
                        sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            }
            break;

        case MI_T2_VMOV_G2S:
            if (is_64) {
                fprintf(out, "\t%s %s, [%%fp+%d]\n", (ins->width == 8u) ? "stx" : "stw",
                        sparc_reg_name(ins->ops[1].u.preg), SPARC64_CONV_OFF);
                fprintf(out, "\t%s [%%fp+%d], %s\n", (ins->width == 8u) ? "ldd" : "ld",
                        SPARC64_CONV_OFF, sparc_reg_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n",
                        sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            }
            break;

        case MI_T2_VMOV_G2D: {
            MPReg d = ins->ops[0].u.preg;
            fprintf(out, "\tst %s, [%%fp-8]\n\tst %s, [%%fp-4]\n",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[2].u.preg));
            fprintf(out, "\tld [%%fp-8], %s\n\tld [%%fp-4], %s\n",
                    sparc_reg_name(d), sparc_fp_lo_name(d));
            break;
        }

        case MI_T2_VMOV_D2G: {
            MPReg s = ins->ops[2].u.preg;
            fprintf(out, "\tst %s, [%%fp-8]\n\tst %s, [%%fp-4]\n",
                    sparc_reg_name(s), sparc_fp_lo_name(s));
            fprintf(out, "\tld [%%fp-8], %s\n\tld [%%fp-4], %s\n",
                    sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
            break;
        }

        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: {
            bool is_d = (ins->width == 8u);
            const char *mn = (ins->op == MI_T2_FADD) ? (is_d ? "faddd" : "fadds")
                           : (ins->op == MI_T2_FSUB) ? (is_d ? "fsubd" : "fsubs")
                           : (ins->op == MI_T2_FMUL) ? (is_d ? "fmuld" : "fmuls")
                                                     : (is_d ? "fdivd" : "fdivs");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    sparc_reg_name(ins->ops[1].u.preg),
                    sparc_reg_name(ins->ops[2].u.preg),
                    sparc_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            bool is_neg = (ins->op == MI_T2_FNEG);
            if (is_64) {
                fprintf(out, "\t%s %s, %s\n",
                        is_neg ? (ins->width == 8u ? "fnegd" : "fnegs")
                               : (ins->width == 8u ? "fabsd" : "fabss"),
                        sparc_reg_name(s), sparc_reg_name(d));
            } else {
                /* SPARCv8 only has fnegs/fabss; for f64 operate on high word and copy low word. */
                fprintf(out, "\t%s %s, %s\n", is_neg ? "fnegs" : "fabss",
                        sparc_reg_name(s), sparc_reg_name(d));
                if (ins->width == 8u && d != s) {
                    fprintf(out, "\tfmovs %s, %s\n", sparc_fp_lo_name(s), sparc_fp_lo_name(d));
                }
            }
            break;
        }

        case MI_T2_FSQRT:
            fprintf(out, "\t%s %s, %s\n",
                    (ins->width == 8u) ? "fsqrtd" : "fsqrts",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_F2F:
            fprintf(out, "\t%s %s, %s\n",
                    (ins->width == 8u) ? "fstod" : "fdtos",
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_I2F: {
            MPReg       d  = ins->ops[0].u.preg;
            const char *dn = sparc_reg_name(d);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            if (is_64) {
                const char *fxt = (ins->width == 8u) ? "fxtod" : "fxtos";
                if (ins->is_signed) {
                    fprintf(out, "\tstx %s, [%%fp+%d]\n\tldd [%%fp+%d], %%f30\n\t%s %%f30, %s\n",
                            sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, fxt, dn);
                } else {
                    uint32_t l_hi = ctx->lbl_seq++, l_done = ctx->lbl_seq++;
                    fprintf(out, "\tcmp %s, 0\n\tbl %%xcc, .L%u_u%u\n\tnop\n", sn, func_id, l_hi);
                    fprintf(out, "\tstx %s, [%%fp+%d]\n\tldd [%%fp+%d], %%f30\n\t%s %%f30, %s\n",
                            sn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, fxt, dn);
                    fprintf(out, "\tba .L%u_u%u\n\tnop\n.L%u_u%u:\n", func_id, l_done, func_id, l_hi);
                    fprintf(out, "\tsrlx %s, 1, %%g1\n\tand %s, 1, %%g2\n\tor %%g1, %%g2, %%g1\n", sn, sn);
                    fprintf(out, "\tstx %%g1, [%%fp+%d]\n\tldd [%%fp+%d], %%f30\n\t%s %%f30, %s\n",
                            SPARC64_CONV_OFF, SPARC64_CONV_OFF, fxt, dn);
                    fprintf(out, "\t%s %s, %s, %s\n.L%u_u%u:\n",
                            (ins->width == 8u) ? "faddd" : "fadds", dn, dn, dn, func_id, l_done);
                }
            } else if (ins->is_signed) {
                fprintf(out, "\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n\t%s %s, %s\n",
                        sn, dn, (ins->width == 8u) ? "fitod" : "fitos", dn, dn);
            } else {
                uint32_t l_pos = ctx->lbl_seq++;
                uint32_t cid = pir_const_pool_add(&ctx->pool, UINT64_C(0x41F0000000000000), 8u);
                MPReg tmp = (d == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
                fprintf(out, "\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n\tfitod %s, %s\n", sn, dn, dn, dn);
                fprintf(out, "\tcmp %s, 0\n\tbge .L%u_s%u\n\tnop\n", sn, func_id, l_pos);
                emit_pool_load_f64(out, false, lp, func_id, cid, tmp);
                fprintf(out, "\tfaddd %s, %s, %s\n.L%u_s%u:\n", dn, sparc_reg_name(tmp), dn, func_id, l_pos);
                if (ins->width == 4u) fprintf(out, "\tfdtos %s, %s\n", dn, dn);
            }
            break;
        }

        case MI_T2_FCVT_F2I: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            MPReg       sr = ins->ops[1].u.preg;
            uint8_t     dw = ins->width ? ins->width : (is_64 ? 8u : 4u);
            uint8_t     sw = ins->aux_width ? ins->aux_width : 8u;
            PirFptoiMode mode = (PirFptoiMode)ins->aux_id;

            MPReg fv = is_64 ? SPARC_F(30u) : ((sr == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u));
            MPReg bt = is_64 ? SPARC_F(28u) : ((fv == SPARC_F(28u)) ? SPARC_F(26u) : SPARC_F(28u));
            if (!is_64 && bt == sr) bt = SPARC_F(26u);
            const char *fvn = sparc_reg_name(fv);
            const char *btn = sparc_reg_name(bt);

            if (sw == 4u) {
                fprintf(out, "\tfstod %s, %s\n", sparc_reg_name(sr), fvn);
            } else if (is_64) {
                fprintf(out, "\tfmovd %s, %s\n", sparc_reg_name(sr), fvn);
            } else {
                fprintf(out, "\tfmovs %s, %s\n\tfmovs %s, %s\n",
                        sparc_reg_name(sr), fvn, sparc_fp_lo_name(sr), sparc_fp_lo_name(fv));
            }

            uint32_t l_done = ctx->lbl_seq++;
            if (mode != PIR_FPTOI_UNSAFE) {
                PirFptoiBounds b = pir_isel_fptoi_bounds(ins->is_signed, dw);
                uint32_t cmin = pir_const_pool_add(&ctx->pool, b.lo_f64_bits, 8u);
                uint32_t cmax = pir_const_pool_add(&ctx->pool, b.hi_f64_bits, 8u);
                uint32_t l_nan = ctx->lbl_seq++, l_min = ctx->lbl_seq++;
                uint32_t l_max = ctx->lbl_seq++, l_ok  = ctx->lbl_seq++;

                if (is_64) {
                    fprintf(out, "\tfcmpd %%fcc0, %s, %s\n\tfbu %%fcc0, .L%u_f%u\n\tnop\n",
                            fvn, fvn, func_id, l_nan);
                    emit_pool_load_f64(out, true, lp, func_id, cmin, bt);
                    fprintf(out, "\tfcmpd %%fcc0, %s, %s\n\t%s %%fcc0, .L%u_f%u\n\tnop\n",
                            fvn, btn, b.lo_use_lt ? "fbl" : "fble", func_id, l_min);
                    emit_pool_load_f64(out, true, lp, func_id, cmax, bt);
                    fprintf(out, "\tfcmpd %%fcc0, %s, %s\n\tfbge %%fcc0, .L%u_f%u\n\tnop\n",
                            fvn, btn, func_id, l_max);
                } else {
                    fprintf(out, "\tfcmpd %s, %s\n\tnop\n\tfbu .L%u_f%u\n\tnop\n",
                            fvn, fvn, func_id, l_nan);
                    emit_pool_load_f64(out, false, lp, func_id, cmin, bt);
                    fprintf(out, "\tfcmpd %s, %s\n\tnop\n\t%s .L%u_f%u\n\tnop\n",
                            fvn, btn, b.lo_use_lt ? "fbl" : "fble", func_id, l_min);
                    emit_pool_load_f64(out, false, lp, func_id, cmax, bt);
                    fprintf(out, "\tfcmpd %s, %s\n\tnop\n\tfbge .L%u_f%u\n\tnop\n",
                            fvn, btn, func_id, l_max);
                }
                fprintf(out, "\tba .L%u_f%u\n\tnop\n", func_id, l_ok);

                fprintf(out, ".L%u_f%u:\n", func_id, l_nan);
                if (mode == PIR_FPTOI_TRAP) fprintf(out, "\t%s\n", is_64 ? "ta 5" : "unimp 0");
                else fprintf(out, "\tmov 0, %s\n\tba .L%u_f%u\n\tnop\n", dn, func_id, l_done);

                fprintf(out, ".L%u_f%u:\n", func_id, l_min);
                if (mode == PIR_FPTOI_TRAP) fprintf(out, "\t%s\n", is_64 ? "ta 5" : "unimp 0");
                else { emit_li(out, is_64, dn, b.sat_min); fprintf(out, "\tba .L%u_f%u\n\tnop\n", func_id, l_done); }

                fprintf(out, ".L%u_f%u:\n", func_id, l_max);
                if (mode == PIR_FPTOI_TRAP) fprintf(out, "\t%s\n", is_64 ? "ta 5" : "unimp 0");
                else { emit_li(out, is_64, dn, b.sat_max); fprintf(out, "\tba .L%u_f%u\n\tnop\n", func_id, l_done); }

                fprintf(out, ".L%u_f%u:\n", func_id, l_ok);
            }

            if (is_64) {
                if (!ins->is_signed && dw == 8u) {
                    uint32_t c63 = pir_const_pool_add(&ctx->pool, UINT64_C(0x43E0000000000000), 8u);
                    uint32_t l_big = ctx->lbl_seq++;
                    emit_pool_load_f64(out, true, lp, func_id, c63, bt);
                    fprintf(out, "\tfcmpd %%fcc0, %s, %s\n\tfbge %%fcc0, .L%u_f%u\n\tnop\n",
                            fvn, btn, func_id, l_big);
                    fprintf(out, "\tfdtox %s, %s\n\tstd %s, [%%fp+%d]\n\tldx [%%fp+%d], %s\n",
                            fvn, fvn, fvn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
                    fprintf(out, "\tba .L%u_f%u\n\tnop\n.L%u_f%u:\n", func_id, l_done, func_id, l_big);
                    fprintf(out, "\tfsubd %s, %s, %s\n\tfdtox %s, %s\n\tstd %s, [%%fp+%d]\n\tldx [%%fp+%d], %s\n",
                            fvn, btn, fvn, fvn, fvn, fvn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
                    fprintf(out, "\tmov 1, %%g1\n\tsllx %%g1, 63, %%g1\n\txor %s, %%g1, %s\n", dn, dn);
                } else {
                    fprintf(out, "\tfdtox %s, %s\n\tstd %s, [%%fp+%d]\n\tldx [%%fp+%d], %s\n",
                            fvn, fvn, fvn, SPARC64_CONV_OFF, SPARC64_CONV_OFF, dn);
                }
            } else if (ins->is_signed || dw < 4u) {
                fprintf(out, "\tfdtoi %s, %s\n\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n",
                        fvn, fvn, fvn, dn);
            } else {
                uint32_t c31 = pir_const_pool_add(&ctx->pool, UINT64_C(0x41E0000000000000), 8u);
                uint32_t l_big = ctx->lbl_seq++;
                emit_pool_load_f64(out, false, lp, func_id, c31, bt);
                fprintf(out, "\tfcmpd %s, %s\n\tnop\n\tfbge .L%u_f%u\n\tnop\n",
                        fvn, btn, func_id, l_big);
                fprintf(out, "\tfdtoi %s, %s\n\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n",
                        fvn, fvn, fvn, dn);
                fprintf(out, "\tba .L%u_f%u\n\tnop\n.L%u_f%u:\n", func_id, l_done, func_id, l_big);
                fprintf(out, "\tfsubd %s, %s, %s\n\tfdtoi %s, %s\n\tst %s, [%%fp-8]\n\tld [%%fp-8], %s\n",
                        fvn, btn, fvn, fvn, fvn, fvn, dn);
                fprintf(out, "\tsethi 2097152, %%g1\n\txor %s, %%g1, %s\n", dn, dn);
            }
            fprintf(out, ".L%u_f%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FCMP_SET: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *an = sparc_reg_name(ins->ops[1].u.preg);
            const char *bn = sparc_reg_name(ins->ops[2].u.preg);
            const char *fb = sparc_fp_br(ins->ops[3].u.cond, ins->aux_id);
            uint32_t l_done = ctx->lbl_seq++;
            if (is_64) {
                fprintf(out, "\t%s %%fcc0, %s, %s\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
                fprintf(out, "\t%s %%fcc0, .L%u_c%u\n\tmov 1, %s\n\tmov 0, %s\n.L%u_c%u:\n",
                        fb, func_id, l_done, dn, dn, func_id, l_done);
            } else {
                fprintf(out, "\t%s %s, %s\n\tnop\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
                fprintf(out, "\t%s .L%u_c%u\n\tmov 1, %s\n\tmov 0, %s\n.L%u_c%u:\n",
                        fb, func_id, l_done, dn, dn, func_id, l_done);
            }
            break;
        }

        case MI_T2_B:
            fprintf(out, "\tba %sBB%u_%u\n\tnop\n", lp, func_id, redir_blk(ctx, ins->ops[0].u.block_id));
            break;

        case MI_T2_BC:
            fprintf(out, "\tcmp %s, %s\n",
                    sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
            emit_cond_br_target(ctx, func_id, ins->ops[2].u.cond, false, 0u,
                                (ins->width == 4u) ? "%icc" : "%xcc",
                                redir_blk(ctx, ins->ops[3].u.block_id));
            break;

        case MI_T2_BCI: {
            const char *an = sparc_reg_name(ins->ops[0].u.preg);
            int64_t imm = sparc_imm_for_mode(ins->ops[1].u.imm, is_64);
            if (sparc_fits_simm13(imm)) {
                fprintf(out, "\tcmp %s, %" PRId64 "\n", an, imm);
            } else {
                emit_li(out, is_64, "%g1", (uint64_t)imm);
                fprintf(out, "\tcmp %s, %%g1\n", an);
            }
            emit_cond_br_target(ctx, func_id, ins->ops[2].u.cond, false, 0u,
                                (ins->width == 4u) ? "%icc" : "%xcc",
                                redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_FBC: {
            const char *an = sparc_reg_name(ins->ops[0].u.preg);
            const char *bn = sparc_reg_name(ins->ops[1].u.preg);
            if (is_64) {
                fprintf(out, "\t%s %%fcc0, %s, %s\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
            } else {
                /* CRITICAL SPARCv8: 1 nop required after fcmps/fcmpd before fb<cc>. */
                fprintf(out, "\t%s %s, %s\n\tnop\n", (ins->width == 8u) ? "fcmpd" : "fcmps", an, bn);
            }
            emit_cond_br_target(ctx, func_id, ins->ops[2].u.cond, true, ins->aux_id, "%fcc0",
                                redir_blk(ctx, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
            emit_cond_br_target(ctx, func_id,
                                (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ,
                                false, 0u, (ins->width == 4u) ? "%icc" : "%xcc",
                                redir_blk(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_SWITCH_TBL: {
            const char *idx = sparc_reg_name(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            fprintf(out, "\tsethi %%hi(.Ljt_%u_%u), %%g1\n", func_id, jtid);
            fprintf(out, "\tor %%g1, %%lo(.Ljt_%u_%u), %%g1\n", func_id, jtid);
            if (is_64) {
                fprintf(out, "\tsllx %s, 3, %%g2\n\tldx [%%g1+%%g2], %%g1\n", idx);
            } else {
                fprintf(out, "\tsll %s, 2, %%g2\n\tld [%%g1+%%g2], %%g1\n", idx);
            }
            fprintf(out, "\tjmp %%g1\n\tnop\n");
            break;
        }

        case MI_T2_CALL:
            fputs("\tcall ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
            fputs("\n\tnop\n", out);
            if (!is_64 && ins->aux_id > 0u) {
                fprintf(out, "\tunimp %u\n", (unsigned)(ins->aux_id - 1u));
            }
            break;

        case MI_T2_CALL_IND:
            fprintf(out, "\tcall %s\n\tnop\n", sparc_reg_name(ins->ops[0].u.preg));
            if (!is_64 && ins->aux_id > 0u) {
                fprintf(out, "\tunimp %u\n", (unsigned)(ins->aux_id - 1u));
            }
            break;

        case MI_T2_DMB:
            fprintf(out, "%s", is_64 ? "\tmembar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore\n" : "\tstbar\n");
            break;

        case MI_T2_ATOMIC_LD: {
            const char *mn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
            fprintf(out, "\t%s [%s], %s\n\tstbar\n", mn,
                    sparc_reg_name(ins->ops[1].u.preg), sparc_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_ATOMIC_ST: {
            const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "st";
            fprintf(out, "\tstbar\n\t%s %s, [%s]\n\tstbar\n", mn,
                    sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
            break;
        }

        case MI_T2_ATOMIC_RMW: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *pn = sparc_reg_name(ins->ops[1].u.preg);
            const char *vn = sparc_reg_name(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (!is_64) {
                const char *lmn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
                const char *smn = (ins->width == 1u) ? "stb"  : (ins->width == 2u) ? "sth"  : "st";
                uint32_t l_spin = ctx->lbl_seq++;
                fprintf(out, "\tsethi %%hi(__pir_sparc32_lock), %%g1\n");
                fprintf(out, "\tor %%g1, %%lo(__pir_sparc32_lock), %%g1\n");
                fprintf(out, ".L%u_s%u:\n\tldstub [%%g1], %%g2\n\tcmp %%g2, 0\n\tbne .L%u_s%u\n\tnop\n",
                        func_id, l_spin, func_id, l_spin);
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
                fprintf(out, "\t%s %%g3, [%s]\n\tstbar\n\tstb %%g0, [%%g1]\n\tmov %%g2, %s\n", smn, pn, dn);
                break;
            }
            uint32_t l_retry = ctx->lbl_seq++;
            fprintf(out, "\tmembar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore\n");
            if (ins->width == 8u || ins->width == 4u) {
                bool is8 = (ins->width == 8u);
                fprintf(out, ".L%u_a%u:\n\t%s [%s], %%g2\n", func_id, l_retry, is8 ? "ldx" : "lduw", pn);
                if (rop == PIR_RMW_ADD)      fprintf(out, "\tadd %%g2, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_SUB) fprintf(out, "\tsub %%g2, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_AND) fprintf(out, "\tand %%g2, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_OR)  fprintf(out, "\tor %%g2, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_XOR) fprintf(out, "\txor %%g2, %s, %%g3\n", vn);
                else                         fprintf(out, "\tmov %s, %%g3\n", vn);
                fprintf(out, "\t%s [%s], %%g2, %%g3\n\tcmp %%g3, %%g2\n\tbne %s, .L%u_a%u\n\tnop\n",
                        is8 ? "casx" : "cas", pn, is8 ? "%xcc" : "%icc", func_id, l_retry);
                if (is8) fprintf(out, "\tmov %%g2, %s\n", dn);
                else     fprintf(out, "\tsrl %%g2, 0, %s\n", dn);
            } else {
                uint32_t l_ok = ctx->lbl_seq++;
                bool is_byte = (ins->width == 1u);
                fprintf(out, "\tandn %s, 3, %%g1\n\tand %s, 3, %%g4\n\tmov %u, %%g2\n\tsub %%g2, %%g4, %%g4\n\tsllx %%g4, 3, %%g4\n",
                        pn, pn, (unsigned)(4u - ins->width));
                fprintf(out, ".L%u_a%u:\n\tlduw [%%g1], %%g2\n\tsrl %%g2, %%g4, %%g3\n", func_id, l_retry);
                if (is_byte) fprintf(out, "\tand %%g3, 255, %%g3\n");
                else         fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                fprintf(out, "\tstw %%g3, [%%fp+%d]\n", SPARC64_CONV_OFF);
                if (rop == PIR_RMW_ADD)      fprintf(out, "\tadd %%g3, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_SUB) fprintf(out, "\tsub %%g3, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_AND) fprintf(out, "\tand %%g3, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_OR)  fprintf(out, "\tor %%g3, %s, %%g3\n", vn);
                else if (rop == PIR_RMW_XOR) fprintf(out, "\txor %%g3, %s, %%g3\n", vn);
                else                         fprintf(out, "\tmov %s, %%g3\n", vn);
                if (is_byte) fprintf(out, "\tand %%g3, 255, %%g3\n");
                else         fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                fprintf(out, "\tsll %%g3, %%g4, %%g3\n\tstw %%g2, [%%fp+%d]\n", SPARC64_CONV_OFF + 4);
                if (is_byte) fprintf(out, "\tmov 255, %%g2\n");
                else         fprintf(out, "\tsethi 64, %%g2\n\tsub %%g2, 1, %%g2\n");
                fprintf(out, "\tsll %%g2, %%g4, %%g2\n\tlduw [%%fp+%d], %%g4\n", SPARC64_CONV_OFF + 4);
                fprintf(out, "\tandn %%g4, %%g2, %%g2\n\tor %%g2, %%g3, %%g3\n");
                fprintf(out, "\tcas [%%g1], %%g4, %%g3\n\tcmp %%g3, %%g4\n\tbe %%icc, .L%u_a%u\n\tnop\n", func_id, l_ok);
                fprintf(out, "\tand %s, 3, %%g4\n\tmov %u, %%g2\n\tsub %%g2, %%g4, %%g4\n",
                        pn, (unsigned)(4u - ins->width));
                fprintf(out, "\tba .L%u_a%u\n\tsllx %%g4, 3, %%g4\n.L%u_a%u:\n", func_id, l_retry, func_id, l_ok);
                fprintf(out, "\tlduw [%%fp+%d], %s\n", SPARC64_CONV_OFF, dn);
            }
            fprintf(out, "\tmembar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore\n");
            break;
        }

        case MI_T2_ATOMIC_CAS: {
            const char *old_n = sparc_reg_name(ins->ops[0].u.preg);
            const char *ok_n  = sparc_reg_name(ins->ops[1].u.preg);
            const char *pn    = sparc_reg_name(ins->ops[2].u.preg);
            const char *exp_n = sparc_reg_name(ins->ops[3].u.preg);
            const char *des_n = sparc_reg_name(ins->ops[4].u.preg);
            if (!is_64) {
                const char *lmn = (ins->width == 1u) ? "ldub" : (ins->width == 2u) ? "lduh" : "ld";
                const char *smn = (ins->width == 1u) ? "stb"  : (ins->width == 2u) ? "sth"  : "st";
                uint32_t l_spin = ctx->lbl_seq++, l_miss = ctx->lbl_seq++;
                fprintf(out, "\tsethi %%hi(__pir_sparc32_lock), %%g1\n\tor %%g1, %%lo(__pir_sparc32_lock), %%g1\n");
                fprintf(out, ".L%u_s%u:\n\tldstub [%%g1], %%g2\n\tcmp %%g2, 0\n\tbne .L%u_s%u\n\tnop\n",
                        func_id, l_spin, func_id, l_spin);
                fprintf(out, "\t%s [%s], %%g2\n", lmn, pn);
                if (ins->width == 1u)      fprintf(out, "\tand %s, 255, %%g3\n", exp_n);
                else if (ins->width == 2u) fprintf(out, "\tsll %s, 16, %%g3\n\tsrl %%g3, 16, %%g3\n", exp_n);
                else                       fprintf(out, "\tmov %s, %%g3\n", exp_n);
                fprintf(out, "\tmov 0, %%g4\n\tcmp %%g2, %%g3\n\tbne .L%u_s%u\n\tnop\n", func_id, l_miss);
                fprintf(out, "\t%s %s, [%s]\n\tmov 1, %%g4\n.L%u_s%u:\n", smn, des_n, pn, func_id, l_miss);
                fprintf(out, "\tstbar\n\tstb %%g0, [%%g1]\n\tmov %%g2, %s\n\tmov %%g4, %s\n", old_n, ok_n);
                break;
            }
            fprintf(out, "\tmembar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore\n");
            if (ins->width == 8u || ins->width == 4u) {
                bool is8 = (ins->width == 8u);
                uint32_t l_done = ctx->lbl_seq++;
                if (is8) {
                    fprintf(out, "\tmov %s, %%g3\n\tmov %s, %%g2\n\tcasx [%s], %%g2, %%g3\n", des_n, exp_n, pn);
                    fprintf(out, "\tcmp %%g3, %%g2\n\tmov %%g3, %s\n", old_n);
                } else {
                    fprintf(out, "\tsrl %s, 0, %%g3\n\tsrl %s, 0, %%g2\n\tcas [%s], %%g2, %%g3\n", des_n, exp_n, pn);
                    fprintf(out, "\tcmp %%g3, %%g2\n\tsrl %%g3, 0, %s\n", old_n);
                }
                fprintf(out, "\tbe %s, .L%u_c%u\n\tmov 1, %s\n\tmov 0, %s\n.L%u_c%u:\n",
                        is8 ? "%xcc" : "%icc", func_id, l_done, ok_n, ok_n, func_id, l_done);
            } else {
                uint32_t l_retry = ctx->lbl_seq++, l_fail = ctx->lbl_seq++, l_done = ctx->lbl_seq++;
                bool is_byte = (ins->width == 1u);
                fprintf(out, "\tandn %s, 3, %%g1\n.L%u_c%u:\n", pn, func_id, l_retry);
                fprintf(out, "\tand %s, 3, %%g4\n\tmov %u, %%g2\n\tsub %%g2, %%g4, %%g4\n\tsllx %%g4, 3, %%g4\n",
                        pn, (unsigned)(4u - ins->width));
                fprintf(out, "\tlduw [%%g1], %%g2\n\tstw %%g2, [%%fp+%d]\n\tsrl %%g2, %%g4, %%g3\n",
                        SPARC64_CONV_OFF + 4);
                if (is_byte) {
                    fprintf(out, "\tand %%g3, 255, %%g3\n\tand %s, 255, %%g2\n", exp_n);
                } else {
                    fprintf(out, "\tsllx %%g3, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n");
                    fprintf(out, "\tsllx %s, 48, %%g2\n\tsrlx %%g2, 48, %%g2\n", exp_n);
                }
                fprintf(out, "\tstw %%g3, [%%fp+%d]\n\tcmp %%g3, %%g2\n\tbne %%icc, .L%u_c%u\n\tnop\n",
                        SPARC64_CONV_OFF, func_id, l_fail);
                if (is_byte) {
                    fprintf(out, "\tand %s, 255, %%g3\n\tmov 255, %%g2\n", des_n);
                } else {
                    fprintf(out, "\tsllx %s, 48, %%g3\n\tsrlx %%g3, 48, %%g3\n\tsethi 64, %%g2\n\tsub %%g2, 1, %%g2\n",
                            des_n);
                }
                fprintf(out, "\tsll %%g3, %%g4, %%g3\n\tsll %%g2, %%g4, %%g2\n");
                fprintf(out, "\tlduw [%%fp+%d], %%g4\n\tandn %%g4, %%g2, %%g2\n\tor %%g2, %%g3, %%g3\n",
                        SPARC64_CONV_OFF + 4);
                fprintf(out, "\tcas [%%g1], %%g4, %%g3\n\tcmp %%g3, %%g4\n\tbne %%icc, .L%u_c%u\n\tnop\n",
                        func_id, l_retry);
                fprintf(out, "\tlduw [%%fp+%d], %s\n\tba .L%u_c%u\n\tmov 1, %s\n",
                        SPARC64_CONV_OFF, old_n, func_id, l_done, ok_n);
                fprintf(out, ".L%u_c%u:\n\tlduw [%%fp+%d], %s\n\tmov 0, %s\n.L%u_c%u:\n",
                        func_id, l_fail, SPARC64_CONV_OFF, old_n, ok_n, func_id, l_done);
            }
            fprintf(out, "\tmembar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore\n");
            break;
        }

        case MI_T2_ADJ_SP: {
            const char *dn = sparc_reg_name(ins->ops[0].u.preg);
            const char *sn = sparc_reg_name(ins->ops[1].u.preg);
            uint64_t min_al = is_64 ? 16u : 8u;
            uint64_t al = (uint64_t)ins->ops[2].u.imm;
            if (al < min_al) al = min_al;
            uint64_t out_off = (uint64_t)ins->aux_id;
            emit_li(out, is_64, "%g1", al - 1u);
            fprintf(out, "\tadd %s, %%g1, %%g2\n\tandn %%g2, %%g1, %%g2\n", sn);
            if (is_64) {
                if (al > 16u) {
                    emit_li(out, true, "%g1", al);
                    fprintf(out, "\tadd %%g2, %%g1, %%g2\n");
                }
                fprintf(out, "\tsub %%sp, %%g2, %%sp\n");
                if (sparc_fits_simm13((int64_t)out_off)) {
                    fprintf(out, "\tadd %%sp, %" PRIu64 ", %s\n", out_off, dn);
                } else {
                    emit_li(out, true, "%g1", out_off);
                    fprintf(out, "\tadd %%sp, %%g1, %s\n", dn);
                }
                if (al > 16u) {
                    emit_li(out, true, "%g1", al - 1u);
                    fprintf(out, "\tadd %s, %%g1, %s\n\tandn %s, %%g1, %s\n", dn, dn, dn, dn);
                }
            } else {
                if (al > 8u) {
                    fprintf(out, "\tadd %%g2, %%g1, %%g2\n\tandn %%g2, 7, %%g2\n");
                }
                fprintf(out, "\tsub %%sp, %%g2, %%g3\n\tandn %%g3, 7, %%sp\n");
                if (sparc_fits_simm13((int64_t)out_off)) {
                    fprintf(out, "\tadd %%sp, %" PRIu64 ", %%g3\n", out_off);
                } else {
                    emit_li(out, false, "%g3", out_off);
                    fprintf(out, "\tadd %%sp, %%g3, %%g3\n");
                }
                if (al > 8u) {
                    fprintf(out, "\tadd %%g3, %%g1, %%g3\n\tandn %%g3, %%g1, %s\n", dn);
                } else {
                    fprintf(out, "\tmov %%g3, %s\n", dn);
                }
            }
            break;
        }

        case MI_VA_START: {
            const char *ap = sparc_reg_name(ins->ops[0].u.preg);
            int64_t va_off = ins->ops[1].u.imm;
            if (sparc_fits_simm13(va_off)) {
                fprintf(out, "\tadd %%fp, %" PRId64 ", %%g2\n", va_off);
            } else {
                emit_li(out, is_64, "%g1", (uint64_t)va_off);
                fprintf(out, "\tadd %%fp, %%g1, %%g2\n");
            }
            fprintf(out, "\t%s %%g2, [%s]\n", is_64 ? "stx" : "st", ap);
            break;
        }

        case MI_T2_TRAP:
            fprintf(out, "\t%s\n", is_64 ? "ta 5" : "unimp 0");
            break;

        default:
            pir_asm_unexpected_op(is_64 ? "sparc64" : "sparc32", ins->op);
    }
}

static void sparc_emit_idx_mem(FILE *out, bool is_64, const MInst *add, const MInst *mem) {
    const char *b1 = sparc_reg_name(add->ops[1].u.preg);
    const char *b2 = sparc_reg_name(add->ops[2].u.preg);
    const char *rn = sparc_reg_name(mem->ops[0].u.preg);
    if (mem->op == MI_T2_LD) {
        fprintf(out, "\t%s [%s+%s], %s\n",
                sparc_ld_mnem(mem->width, mem->is_signed, is_64), b1, b2, rn);
    } else if (mem->op == MI_T2_ST) {
        fprintf(out, "\t%s %s, [%s+%s]\n",
                sparc_st_mnem(mem->width, is_64), rn, b1, b2);
    } else if (mem->op == MI_T2_VLD) {
        fprintf(out, "\t%s [%s+%s], %s\n", (mem->width == 8u) ? "ldd" : "ld", b1, b2, rn);
    } else {
        fprintf(out, "\t%s %s, [%s+%s]\n", (mem->width == 8u) ? "std" : "st", rn, b1, b2);
    }
}

static void sparc_emit_blocks_opt(SparcAsmCtx *ctx, const PirModule *mod,
                                  const MFunc *mf, const uint32_t *blk_redir,
                                  const bool *blk_skip, const uint32_t *next_live) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t func_id = mf->fn_index;
    uint32_t nb = mf->blocks.len;
    bool is_64 = ctx->is_64;
    PirDwarfLocState loc_st = {0};

    /* Hoist delay-slot / indexed-mem scratch arrays to function scope (1 alloc per function). */
    uint32_t max_n = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        if (mf->blocks.data[b].insts.len > max_n) max_n = mf->blocks.data[b].insts.len;
    }
    int32_t *ds_idx      = max_n ? (int32_t *)malloc((size_t)max_n * sizeof(int32_t)) : NULL;
    uint8_t *ds_consumed = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    uint8_t *idx_mem_src = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    uint8_t *idx_mem_dst = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    if (max_n && (!ds_idx || !ds_consumed || !idx_mem_src || !idx_mem_dst)) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        const MBlock *mb = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, func_id, b);
        uint32_t n = mb->insts.len;
        if (n == 0u) continue;
        uint32_t nl = next_live[b];

        sparc_plan_block_opt(mb, is_64, is_64 && ctx->need_branch_relax,
                             blk_redir, nl, ds_idx, ds_consumed, idx_mem_src, idx_mem_dst);

        for (uint32_t j = 0u; j < n; ++j) {
            if (ds_consumed[j] || idx_mem_src[j]) continue;
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == nl) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            if (idx_mem_dst[j]) {
                sparc_emit_idx_mem(out, is_64, &mb->insts.data[j - 1u], ins);
                continue;
            }
            if (ds_idx[j] >= 0) {
                const MInst *ds = &mb->insts.data[(uint32_t)ds_idx[j]];
                const char *ccreg = (ins->width == 4u) ? "%icc" : "%xcc";
                switch ((unsigned)ins->op) {
                    case MI_T2_B:
                        fprintf(out, "\tba %sBB%u_%u\n", lp, func_id, redir_blk(ctx, ins->ops[0].u.block_id));
                        break;
                    case MI_T2_BC:
                        fprintf(out, "\tcmp %s, %s\n",
                                sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
                        if (is_64) {
                            fprintf(out, "\t%s %s, %sBB%u_%u\n", sparc_int_br(ins->ops[2].u.cond),
                                    ccreg, lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
                        } else {
                            fprintf(out, "\t%s %sBB%u_%u\n", sparc_int_br(ins->ops[2].u.cond),
                                    lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
                        }
                        break;
                    case MI_T2_BCI:
                        fprintf(out, "\tcmp %s, %" PRId64 "\n",
                                sparc_reg_name(ins->ops[0].u.preg),
                                sparc_imm_for_mode(ins->ops[1].u.imm, is_64));
                        if (is_64) {
                            fprintf(out, "\t%s %s, %sBB%u_%u\n", sparc_int_br(ins->ops[2].u.cond),
                                    ccreg, lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
                        } else {
                            fprintf(out, "\t%s %sBB%u_%u\n", sparc_int_br(ins->ops[2].u.cond),
                                    lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
                        }
                        break;
                    case MI_T2_FBC:
                        fprintf(out, "\t%s %%fcc0, %s, %s\n",
                                (ins->width == 8u) ? "fcmpd" : "fcmps",
                                sparc_reg_name(ins->ops[0].u.preg), sparc_reg_name(ins->ops[1].u.preg));
                        fprintf(out, "\t%s %%fcc0, %sBB%u_%u\n",
                                sparc_fp_br(ins->ops[2].u.cond, ins->aux_id),
                                lp, func_id, redir_blk(ctx, ins->ops[3].u.block_id));
                        break;
                    case MI_T2_BR_Z:
                    case MI_T2_BR_NZ: {
                        const char *bmn = (ins->op == MI_T2_BR_Z) ? "be" : "bne";
                        fprintf(out, "\tcmp %s, 0\n", sparc_reg_name(ins->ops[0].u.preg));
                        if (is_64) {
                            fprintf(out, "\t%s %s, %sBB%u_%u\n", bmn, ccreg,
                                    lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
                        } else {
                            fprintf(out, "\t%s %sBB%u_%u\n", bmn,
                                    lp, func_id, redir_blk(ctx, ins->ops[1].u.block_id));
                        }
                        break;
                    }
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
                emit_inst_sparc(ctx, mf, ds);
                continue;
            }
            emit_inst_sparc(ctx, mf, ins);
        }
    }

    free(ds_idx);
    free(ds_consumed);
    free(idx_mem_src);
    free(idx_mem_dst);
}

static bool sparc_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    SparcAsmCtx *ctx = (SparcAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    uint32_t func_id = mf->fn_index;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir         = blk_redir;
    ctx->pool              = (PirConstPool){0};
    ctx->lbl_seq           = 0u;
    ctx->need_branch_relax = ctx->is_64 && (sparc64_estimate_words(mf) > 200000u);

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_quote_leading_dot);
    sparc_emit_blocks_opt(ctx, mod, mf, blk_redir, blk_skip, next_live);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_quote_leading_dot);
    fputc('\n', out);

    pir_asm_emit_const_pool(out, target, func_id, &ctx->pool, "fc_", NULL);
    if (mf->jtables.len > 0u) {
        fputs("\t.section .rodata\n", out);
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align %u\n.Ljt_%u_%u:\n", ctx->is_64 ? 3u : 2u, func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t%s %sBB%u_%u\n",
                        ctx->is_64 ? ".xword" : ".word",
                        lp, func_id, redir_blk(ctx, jt->targets[e]));
            }
        }
        fputc('\n', out);
    }

    pir_const_pool_free(&ctx->pool);
    ctx->blk_redir = NULL;
    free(next_live);
    free(blk_redir);
    free(blk_skip);
    return true;
}

static void sparc_asm_emitter_init(PirCodeEmitter *em, FILE *out,
                                   const PirTargetSpec *target, bool is_64) {
    SparcAsmCtx *ctx = (SparcAsmCtx *)calloc(1u, sizeof(SparcAsmCtx));
    if (!ctx) abort();
    ctx->is_64 = is_64;
    pir_asm_std_emitter_setup(em, &ctx->base, out, target,
                              pir_asm_quote_leading_dot, sparc_emit_function);
}

void pir_sparc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    sparc_asm_emitter_init(em, out, target, false);
}

void pir_sparc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    sparc_asm_emitter_init(em, out, target, true);
}

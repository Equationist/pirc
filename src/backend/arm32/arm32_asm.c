/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * ARM 32-bit (ARMv7-A A32 + IDIV + VFPv3-D16 / soft-float) ELF Assembly Emitter.
 *
 * Emits unified ARM A32 syntax (.syntax unified, .arm) compatible with
 * LLVM-MC (clang --target=armv7-unknown-eabihf / armv7-unknown-linux-gnueabihf) and GNU as.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    uint32_t        local_lbl_seq;
} Arm32AsmCtx;

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static MPReg pick_tmp(MPReg avoid1, MPReg avoid2) {
    if (T2_R12 != avoid1 && T2_R12 != avoid2) return T2_R12;
    if (T2_R11 != avoid1 && T2_R11 != avoid2) return T2_R11;
    return T2_R10;
}

static bool arm32_is_imm12(uint32_t v) {
    for (uint32_t rot = 0u; rot < 32u; rot += 2u) {
        uint32_t r = (rot == 0u) ? v : ((v << rot) | (v >> (32u - rot)));
        if (r <= 0xFFu) return true;
    }
    return false;
}

static uint32_t redir_blk(const Arm32AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_li32(FILE *out, MPReg dst, uint32_t val) {
    const char *d = gp_name(dst);
    if (arm32_is_imm12(val)) {
        fprintf(out, "\tmov %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (arm32_is_imm12(~val)) {
        fprintf(out, "\tmvn %s, #%u\n", d, (unsigned)(~val));
        return;
    }
    uint16_t lo = (uint16_t)(val & 0xFFFFu);
    uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
    fprintf(out, "\tmovw %s, #%u\n", d, (unsigned)lo);
    if (hi != 0u) {
        fprintf(out, "\tmovt %s, #%u\n", d, (unsigned)hi);
    }
}

static void emit_cmp_imm32(FILE *out, MPReg lhs, uint32_t imm) {
    if (arm32_is_imm12(imm)) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
    } else if (imm != 0u && arm32_is_imm12(0u - imm)) {
        fprintf(out, "\tcmn %s, #%u\n", gp_name(lhs), (unsigned)(0u - imm));
    } else {
        MPReg tmp = pick_tmp(lhs, lhs);
        emit_li32(out, tmp, imm);
        fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(tmp));
    }
}

static void emit_add_imm32(FILE *out, MPReg dst, MPReg src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
        return;
    }
    if (s32 > 0 && arm32_is_imm12((uint32_t)s32)) {
        fprintf(out, "\tadd %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)(uint32_t)s32);
        return;
    }
    if (s32 < 0) {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        if (arm32_is_imm12(mag)) {
            fprintf(out, "\tsub %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)mag);
            return;
        }
    }
    if (dst != src && dst != T2_SP) {
        emit_li32(out, dst, (uint32_t)s32);
        fprintf(out, "\tadd %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
        return;
    }
    MPReg tmp = pick_tmp(dst, src);
    emit_li32(out, tmp, (uint32_t)s32);
    fprintf(out, "\tadd %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(tmp));
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Arm32AsmCtx *ctx = (Arm32AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_T2_LI:
            emit_li32(out, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_T2_SYM_ADDR: {
            MPReg rd = ins->ops[0].u.preg;
            const char *d = gp_name(rd);
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (ins->ops[1].u.sym.is_tls) {
                /* ARMv7-A Variant-I LE-TLS via TPIDRURO (cp15 c13, c0, 3) + R_ARM_TLS_LE32 (TPOFF). */
                MPReg tp = pick_tmp(rd, T2_SP);
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tmrc p15, 0, %s, c13, c0, 3\n", gp_name(tp));
                fprintf(out, "\tldr %s, %stls_%u\n", d, lp, seq);
                fprintf(out, "\tb %stls_end_%u\n", lp, seq);
                fprintf(out, "\t.p2align 2\n");
                fprintf(out, "%stls_%u:\n", lp, seq);
                fputs("\t.word ", out);
                pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
                fputs("(TPOFF)\n", out);
                fprintf(out, "%stls_end_%u:\n", lp, seq);
                fprintf(out, "\tadd %s, %s, %s\n", d, gp_name(tp), d);
                if (off != 0) emit_add_imm32(out, rd, rd, off);
                return;
            }
            fprintf(out, "\tmovw %s, :lower16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputc('\n', out);
            fprintf(out, "\tmovt %s, :upper16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputc('\n', out);
            return;
        }

        case MI_T2_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh")
                                                : "ldr";
            int64_t lim = (ins->width == 2u || (ins->width == 1u && ins->is_signed)) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(dst), gp_name(base), disp);
            } else if (dst != base) {
                emit_add_imm32(out, dst, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(dst));
            } else {
                MPReg tmp = pick_tmp(dst, base);
                emit_add_imm32(out, tmp, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(tmp));
            }
            return;
        }

        case MI_T2_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? "strb"
                           : (ins->width == 2u) ? "strh" : "str";
            int64_t lim = (ins->width == 2u) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(src), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(src, base);
                emit_add_imm32(out, tmp, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(tmp));
            }
            return;
        }

        case MI_T2_LD_IDX: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh")
                                                : "ldr";
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(dst), gp_name(base), gp_name(idx));
            } else {
                fprintf(out, "\t%s %s, [%s, %s, lsl #%u]\n", mn, gp_name(dst), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_ST_IDX: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = (ins->width == 1u) ? "strb"
                           : (ins->width == 2u) ? "strh" : "str";
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(src), gp_name(base), gp_name(idx));
            } else {
                fprintf(out, "\t%s %s, [%s, %s, lsl #%u]\n", mn, gp_name(src), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_PUSH:
            fputs("\tpush ", out);
            pir_asm_arm32_emit_reg_list(out, (uint32_t)ins->ops[0].u.imm);
            fputc('\n', out);
            return;

        case MI_T2_POP:
            fputs("\tpop ", out);
            pir_asm_arm32_emit_reg_list(out, (uint32_t)ins->ops[0].u.imm);
            fputc('\n', out);
            return;

        case MI_T2_VPUSH:
        case MI_T2_VPOP: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            const char *mn = (ins->op == MI_T2_VPUSH) ? "vpush" : "vpop";
            if (cnt == 1u) fprintf(out, "\t%s {d%u}\n", mn, first);
            else           fprintf(out, "\t%s {d%u-d%u}\n", mn, first, first + cnt - 1u);
            return;
        }

        case MI_T2_ADJ_SP:
            emit_add_imm32(out, T2_SP, T2_SP, ins->ops[0].u.imm);
            return;

        case MI_T2_ADD:
            fprintf(out, "\tadd %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_ADDI:
            emit_add_imm32(out, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_T2_SUB:
            fprintf(out, "\tsub %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_NEG:
            fprintf(out, "\trsb %s, %s, #0\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_MUL:
            fprintf(out, "\tmul %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_MLA:
            fprintf(out, "\tmla %s, %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;

        case MI_T2_MLS:
            fprintf(out, "\tmls %s, %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            if (dlo == dhi) {
                MPReg tmp = pick_tmp(dlo, lhs);
                if (tmp == rhs) tmp = T2_R11;
                fprintf(out, "\t%s %s, %s, %s, %s\n",
                        ins->is_signed ? "smull" : "umull",
                        gp_name(tmp), gp_name(dhi), gp_name(lhs), gp_name(rhs));
            } else {
                fprintf(out, "\t%s %s, %s, %s, %s\n",
                        ins->is_signed ? "smull" : "umull",
                        gp_name(dlo), gp_name(dhi), gp_name(lhs), gp_name(rhs));
            }
            return;
        }

        case MI_T2_DIV:
            fprintf(out, "\t%s %s, %s, %s\n",
                    ins->is_signed ? "sdiv" : "udiv",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_AND:
            fprintf(out, "\tand %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_OR:
            fprintf(out, "\torr %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_XOR:
            fprintf(out, "\teor %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_ANDI && imm == 0xFFFFu) {
                fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(s));
                return;
            }
            if (ins->op == MI_T2_ANDI && !arm32_is_imm12(imm) && arm32_is_imm12(~imm)) {
                fprintf(out, "\tbic %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                return;
            }
            if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                fprintf(out, "\tmvn %s, %s\n", gp_name(d), gp_name(s));
                return;
            }
            const char *mn = (ins->op == MI_T2_ANDI) ? "and"
                           : (ins->op == MI_T2_ORI)  ? "orr" : "eor";
            if (arm32_is_imm12(imm)) {
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), (unsigned)imm);
            } else {
                MPReg tmp = pick_tmp(d, s);
                emit_li32(out, tmp, imm);
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(tmp));
            }
            return;
        }

        case MI_T2_SHL:
            fprintf(out, "\tlsl %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_LSR:
            fprintf(out, "\tlsr %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_ASR:
            fprintf(out, "\tasr %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsl"
                               : (ins->op == MI_T2_LSRI) ? "lsr" : "asr";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_T2_EXT: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "sxtb" : "uxtb")
                                                : (ins->is_signed ? "sxth" : "uxth");
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_T2_BITOP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 0u) {
                fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 1u) {
                fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
                fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(d));
            } else if (ins->aux_id == 2u) {
                if (ins->width == 2u) {
                    fprintf(out, "\trev16 %s, %s\n", gp_name(d), gp_name(s));
                    fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(d));
                } else {
                    fprintf(out, "\trev %s, %s\n", gp_name(d), gp_name(s));
                }
            } else if (ins->aux_id == 3u) {
                fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
            } else {
                /* SWAR 32-bit popcount using two temps distinct from d and s. */
                static const MPReg CANDS[4] = { T2_R12, T2_R11, T2_R10, T2_R0 };
                MPReg t0 = MREG_NONE, t1 = MREG_NONE;
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (CANDS[k] != d && CANDS[k] != s) {
                        if (t0 == MREG_NONE) t0 = CANDS[k];
                        else { t1 = CANDS[k]; break; }
                    }
                }
                uint32_t save_mask = 0u;
                if (t0 != T2_R12) save_mask |= (1u << t2_reg_num(t0));
                if (t1 != T2_R12) save_mask |= (1u << t2_reg_num(t1));
                if (save_mask != 0u) {
                    fputs("\tpush ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
                const char *dn = gp_name(d), *sn = gp_name(s), *a = gp_name(t0), *b = gp_name(t1);
                if (d != s) fprintf(out, "\tmov %s, %s\n", dn, sn);
                emit_li32(out, t0, 0x55555555u);
                fprintf(out, "\tand %s, %s, %s, lsr #1\n", b, a, dn);
                fprintf(out, "\tsub %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x33333333u);
                fprintf(out, "\tand %s, %s, %s\n", b, dn, a);
                fprintf(out, "\tand %s, %s, %s, lsr #2\n", dn, a, dn);
                fprintf(out, "\tadd %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x0F0F0F0Fu);
                fprintf(out, "\tadd %s, %s, %s, lsr #4\n", dn, dn, dn);
                fprintf(out, "\tand %s, %s, %s\n", dn, dn, a);
                emit_li32(out, t0, 0x01010101u);
                fprintf(out, "\tmul %s, %s, %s\n", dn, dn, a);
                fprintf(out, "\tlsr %s, %s, #24\n", dn, dn);
                if (save_mask != 0u) {
                    fputs("\tpop ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
            }
            return;
        }

        case MI_T2_CMP_SET: {
            const char *d = gp_name(ins->ops[0].u.preg);
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            fprintf(out, "\tmov%s %s, #1\n", pir_asm_arm32_cond_str(cc), d);
            fprintf(out, "\tmov%s %s, #0\n", pir_asm_arm32_cond_str(inv), d);
            return;
        }

        case MI_T2_CMPI_SET: {
            const char *d = gp_name(ins->ops[0].u.preg);
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            emit_cmp_imm32(out, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            fprintf(out, "\tmov%s %s, #1\n", pir_asm_arm32_cond_str(cc), d);
            fprintf(out, "\tmov%s %s, #0\n", pir_asm_arm32_cond_str(inv), d);
            return;
        }

        case MI_T2_SELECT: {
            MPReg dr = ins->ops[0].u.preg, tr = ins->ops[2].u.preg, fr = ins->ops[3].u.preg;
            const char *d = gp_name(dr);
            const char *c = gp_name(ins->ops[1].u.preg);
            const char *tv = gp_name(tr);
            const char *fv = gp_name(fr);
            if (tr == fr) {
                if (dr != tr) fprintf(out, "\tmov %s, %s\n", d, tv);
                return;
            }
            fprintf(out, "\tcmp %s, #0\n", c);
            if (dr != tr) fprintf(out, "\tmovne %s, %s\n", d, tv);
            if (dr != fr) fprintf(out, "\tmoveq %s, %s\n", d, fv);
            return;
        }

        case MI_T2_CMP_SELECT: {
            MPReg dr = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            MPReg tr = ins->ops[3].u.preg, fr = ins->ops[4].u.preg;
            MCond cc = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            if (tr == fr) {
                if (dr != tr) fprintf(out, "\tmov %s, %s\n", gp_name(dr), gp_name(tr));
                return;
            }
            if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm32(out, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(ins->ops[2].u.preg));
            }
            if (dr != tr) fprintf(out, "\tmov%s %s, %s\n", pir_asm_arm32_cond_str(cc), gp_name(dr), gp_name(tr));
            if (dr != fr) fprintf(out, "\tmov%s %s, %s\n", pir_asm_arm32_cond_str(inv), gp_name(dr), gp_name(fr));
            return;
        }

        case MI_T2_VLD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                if (is64) fprintf(out, "\tvldr.64 d%u, [%s, #%" PRId64 "]\n", t2_reg_num(dst), gp_name(base), disp);
                else      fprintf(out, "\tvldr.32 s%u, [%s, #%" PRId64 "]\n", t2_s_lo(dst), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                fprintf(out, "\tpush {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvldr.64 d%u, [%s]\n", t2_reg_num(dst), gp_name(tmp));
                else      fprintf(out, "\tvldr.32 s%u, [%s]\n", t2_s_lo(dst), gp_name(tmp));
                fprintf(out, "\tpop {%s}\n", gp_name(tmp));
            }
            return;
        }

        case MI_T2_VST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                if (is64) fprintf(out, "\tvstr.64 d%u, [%s, #%" PRId64 "]\n", t2_reg_num(src), gp_name(base), disp);
                else      fprintf(out, "\tvstr.32 s%u, [%s, #%" PRId64 "]\n", t2_s_lo(src), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                fprintf(out, "\tpush {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvstr.64 d%u, [%s]\n", t2_reg_num(src), gp_name(tmp));
                else      fprintf(out, "\tvstr.32 s%u, [%s]\n", t2_s_lo(src), gp_name(tmp));
                fprintf(out, "\tpop {%s}\n", gp_name(tmp));
            }
            return;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(s));
                else                  fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(s));
            }
            return;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (ins->width == 8u) {
                emit_li32(out, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                emit_li32(out, T2_R11, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                fprintf(out, "\tvmov d%u, r12, r11\n", t2_reg_num(d));
            } else {
                emit_li32(out, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                fprintf(out, "\tvmov s%u, r12\n", t2_s_lo(d));
            }
            return;
        }

        case MI_T2_VMOV_G2S:
            fprintf(out, "\tvmov s%u, %s\n", t2_s_lo(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_VMOV_S2G:
            fprintf(out, "\tvmov %s, s%u\n", gp_name(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg));
            return;

        case MI_T2_VMOV_G2D:
            fprintf(out, "\tvmov d%u, %s, %s\n",
                    t2_reg_num(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_VMOV_D2G:
            fprintf(out, "\tvmov %s, %s, d%u\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            return;

        case MI_T2_PACK_S2: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == b && d != a) {
                fprintf(out, "\tvmov.f32 s30, s%u\n", t2_s_lo(b));
                fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(a));
                fprintf(out, "\tvmov.f32 s%u, s30\n", t2_s_hi(d));
            } else {
                if (d != a) fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(a));
                fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_hi(d), t2_s_lo(b));
            }
            return;
        }

        case MI_T2_UNPACK_S: {
            uint32_t d_s = t2_s_lo(ins->ops[0].u.preg);
            uint32_t s_s = t2_s_lo(ins->ops[1].u.preg) + (uint32_t)(ins->aux_width & 1u);
            if (d_s != s_s) fprintf(out, "\tvmov.f32 s%u, s%u\n", d_s, s_s);
            return;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            const char *mn = (ins->op == MI_T2_FADD) ? "vadd"
                           : (ins->op == MI_T2_FSUB) ? "vsub"
                           : (ins->op == MI_T2_FMUL) ? "vmul" : "vdiv";
            if (ins->width == 8u) {
                fprintf(out, "\t%s.f64 d%u, d%u, d%u\n", mn,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\t%s.f32 s%u, s%u, s%u\n", mn,
                        t2_s_lo(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg), t2_s_lo(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT: {
            const char *mn = (ins->op == MI_T2_FNEG) ? "vneg"
                           : (ins->op == MI_T2_FABS) ? "vabs" : "vsqrt";
            if (ins->width == 8u) {
                fprintf(out, "\t%s.f64 d%u, d%u\n", mn,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\t%s.f32 s%u, s%u\n", mn,
                        t2_s_lo(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg));
            }
            return;
        }

        case MI_T2_FCVT_F2F:
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.f64.f32 d%u, s%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcvt.f32.f64 s%u, d%u\n",
                        t2_s_lo(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            }
            return;

        case MI_T2_FCVT_I2F: {
            const char *st = ins->is_signed ? "s32" : "u32";
            fprintf(out, "\tvmov s30, %s\n", gp_name(ins->ops[1].u.preg));
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.f64.%s d%u, s30\n", st, t2_reg_num(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tvcvt.f32.%s s%u, s30\n", st, t2_s_lo(ins->ops[0].u.preg));
            }
            return;
        }

        case MI_T2_FCVT_F2I: {
            const char *dt = ins->is_signed ? "s32" : "u32";
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.%s.f64 s30, d%u\n", dt, t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcvt.%s.f32 s30, s%u\n", dt, t2_s_lo(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmov %s, s30\n", gp_name(ins->ops[0].u.preg));
            return;
        }

        case MI_T2_FCMP_SET: {
            const char *d = gp_name(ins->ops[0].u.preg);
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_lo(ins->ops[1].u.preg), t2_s_lo(ins->ops[2].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            if (ins->aux_id == 2u) {
                fprintf(out, "\tmov %s, #0\n", d);
                fprintf(out, "\tmovvc %s, #1\n", d);
                fprintf(out, "\tmoveq %s, #0\n", d);
            } else if (ins->aux_id == 1u) {
                MCond cc = ins->ops[3].u.cond;
                fprintf(out, "\tmov %s, #0\n", d);
                fprintf(out, "\tmovvs %s, #1\n", d);
                fprintf(out, "\tmov%s %s, #1\n", pir_asm_arm32_cond_str(cc), d);
            } else {
                MCond cc = ins->ops[3].u.cond;
                MCond inv = pir_asm_invert_cond(cc);
                fprintf(out, "\tmov%s %s, #1\n", pir_asm_arm32_cond_str(cc), d);
                fprintf(out, "\tmov%s %s, #0\n", pir_asm_arm32_cond_str(inv), d);
            }
            return;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            fprintf(out, "\tcmp %s, #0\n", gp_name(c));
            if (ins->width == 8u) {
                fprintf(out, "\tvmovne.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                fprintf(out, "\tvmoveq.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(fv));
            } else {
                fprintf(out, "\tvmovne.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(tv));
                fprintf(out, "\tvmoveq.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(fv));
            }
            return;
        }

        case MI_T2_DMB:
            fprintf(out, "\tdmb ish\n");
            return;

        case MI_T2_ATOMIC_LD: {
            const char *mn = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_ST: {
            const char *mn = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            MPReg t_nv = T2_R12, t_st = T2_R11;
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "%srmw_%u:\n", lp, seq);
            fprintf(out, "\t%s %s, [%s]\n", ldx, gp_name(d), gp_name(p));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: fprintf(out, "\tmov %s, %s\n", gp_name(t_nv), gp_name(v)); break;
                case PIR_RMW_ADD:  fprintf(out, "\tadd %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_SUB:  fprintf(out, "\tsub %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_AND:  fprintf(out, "\tand %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_OR:   fprintf(out, "\torr %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_XOR:  fprintf(out, "\teor %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            fprintf(out, "\t%s %s, %s, [%s]\n", stx, gp_name(t_st), gp_name(t_nv), gp_name(p));
            fprintf(out, "\tcmp %s, #0\n", gp_name(t_st));
            fprintf(out, "\tbne %srmw_%u\n", lp, seq);
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "%scas_lp_%u:\n", lp, seq);
            fprintf(out, "\t%s %s, [%s]\n", ldx, gp_name(d_old), gp_name(p));
            fprintf(out, "\tcmp %s, %s\n", gp_name(d_old), gp_name(exp));
            fprintf(out, "\tbne %scas_fail_%u\n", lp, seq);
            fprintf(out, "\t%s r12, %s, [%s]\n", stx, gp_name(des), gp_name(p));
            fprintf(out, "\tcmp r12, #0\n");
            fprintf(out, "\tbne %scas_lp_%u\n", lp, seq);
            fprintf(out, "\tmov %s, #1\n", gp_name(d_ok));
            fprintf(out, "\tb %scas_done_%u\n", lp, seq);
            fprintf(out, "%scas_fail_%u:\n", lp, seq);
            fprintf(out, "\tclrex\n");
            fprintf(out, "\tmov %s, #0\n", gp_name(d_ok));
            fprintf(out, "%scas_done_%u:\n", lp, seq);
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_B:
            fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_T2_BC: {
            MCond cc = ins->ops[2].u.cond;
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BCI: {
            MCond cc = ins->ops[2].u.cond;
            emit_cmp_imm32(out, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_FBC: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_lo(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (arm32_is_imm12(imm)) {
                    fprintf(out, "\ttst %s, #%u\n", gp_name(lhs), (unsigned)imm);
                } else {
                    MPReg tmp = pick_tmp(lhs, lhs);
                    emit_li32(out, tmp, imm);
                    fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(tmp));
                }
            } else {
                fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(ins->ops[1].u.preg));
            }
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, #0\n", gp_name(ins->ops[0].u.preg));
            fprintf(out, "\t%s %sF%u_B%u\n", (ins->op == MI_T2_BR_NZ) ? "bne" : "beq",
                    lp, mf->fn_index, redir_blk(ctx, ins->ops[1].u.block_id));
            return;

        case MI_T2_CALL:
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_T2_CALL_IND:
            fprintf(out, "\tblx %s\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (arm32_is_imm12(jt->num_entries)) {
                fprintf(out, "\tcmp %s, #%u\n", gp_name(idx), jt->num_entries);
            } else {
                emit_li32(out, T2_R12, jt->num_entries);
                fprintf(out, "\tcmp %s, r12\n", gp_name(idx));
            }
            fprintf(out, "\tbhs %sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "\tadr r12, %sF%u_JT%u\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tldr pc, [r12, %s, lsl #2]\n", gp_name(idx));
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_T2_RET:
            fprintf(out, "\tbx lr\n");
            return;

        case MI_T2_TRAP:
            fprintf(out, "\tudf #0\n");
            return;

        default:
            pir_asm_unexpected_op("arm32", ins->op);
    }
}

static bool arm32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Arm32AsmCtx *ctx = (Arm32AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "%", pir_asm_arm32_needs_sym_quote);
    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_T2_B, false, emit_inst, ctx);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_arm32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Arm32AsmCtx *ctx = (Arm32AsmCtx *)calloc(1u, sizeof(Arm32AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, arm32_emit_function);
    ctx->base.header_prefix = target->caps.has_hw_fp
        ? "@ Generated by pirc (ARM32 A32 ARMv7-A VFPv3-D16)\n\t.syntax unified\n\t.arch armv7-a\n\t.arch_extension idiv\n\t.fpu vfpv3-d16\n\t.arm\n"
        : "@ Generated by pirc (ARM32 A32 ARMv7-A soft-float)\n\t.syntax unified\n\t.arch armv7-a\n\t.arch_extension idiv\n\t.arm\n";
}

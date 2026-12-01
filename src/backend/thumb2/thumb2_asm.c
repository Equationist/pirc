/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) ELF Assembly Emitter.
 *
 * Emits unified Thumb-2 syntax (.syntax unified, .thumb, .thumb_func) compatible with
 * LLVM-MC (clang --target=thumbv7em-none-eabihf / thumbv7m-none-eabi) and GNU as.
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
} T2AsmCtx;

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static bool t2_is_lo(MPReg r) {
    return t2_reg_num(r) <= 7u;
}

static MPReg pick_tmp(MPReg avoid1, MPReg avoid2) {
    if (T2_R12 != avoid1 && T2_R12 != avoid2) return T2_R12;
    if (T2_R11 != avoid1 && T2_R11 != avoid2) return T2_R11;
    return T2_R10;
}

static bool t2_is_mod_imm(uint32_t v) {
    if (v <= 0xFFu) return true;
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) return true;
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) return true;
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) return true;
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    return clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u;
}

static const char *t2_vfp_imm_str(uint64_t bits, bool is64) {
    if (!is64) {
        switch ((uint32_t)(bits & 0xFFFFFFFFu)) {
            case 0x3F800000u: return "1.0";
            case 0xBF800000u: return "-1.0";
            case 0x40000000u: return "2.0";
            case 0xC0000000u: return "-2.0";
            case 0x3F000000u: return "0.5";
            case 0xBF000000u: return "-0.5";
            case 0x40400000u: return "3.0";
            case 0xC0400000u: return "-3.0";
            case 0x40800000u: return "4.0";
            case 0xC0800000u: return "-4.0";
            case 0x3E800000u: return "0.25";
            case 0xBE800000u: return "-0.25";
            default: return NULL;
        }
    }
    switch (bits) {
        case UINT64_C(0x3FF0000000000000): return "1.0";
        case UINT64_C(0xBFF0000000000000): return "-1.0";
        case UINT64_C(0x4000000000000000): return "2.0";
        case UINT64_C(0xC000000000000000): return "-2.0";
        case UINT64_C(0x3FE0000000000000): return "0.5";
        case UINT64_C(0xBFE0000000000000): return "-0.5";
        case UINT64_C(0x4008000000000000): return "3.0";
        case UINT64_C(0xC008000000000000): return "-3.0";
        case UINT64_C(0x4010000000000000): return "4.0";
        case UINT64_C(0xC010000000000000): return "-4.0";
        case UINT64_C(0x3FD0000000000000): return "0.25";
        case UINT64_C(0xBFD0000000000000): return "-0.25";
        default: return NULL;
    }
}

static uint32_t redir_blk(const T2AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_li32(FILE *out, MPReg dst, uint32_t val) {
    const char *d = gp_name(dst);
    if (val <= 255u && t2_is_lo(dst)) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (t2_is_mod_imm(val)) {
        fprintf(out, "\tmov.w %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (t2_is_mod_imm(~val)) {
        fprintf(out, "\tmvn.w %s, #%u\n", d, (unsigned)(~val));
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
    if (t2_is_mod_imm(imm)) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
    } else if (imm != 0u && t2_is_mod_imm(0u - imm)) {
        fprintf(out, "\tcmn.w %s, #%u\n", gp_name(lhs), (unsigned)(0u - imm));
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
    if (dst == T2_SP && src == T2_SP) {
        if (s32 > 0 && s32 <= 508 && (s32 & 3) == 0) {
            fprintf(out, "\tadd sp, #%d\n", s32);
            return;
        }
        if (s32 < 0 && s32 >= -508 && ((-s32) & 3) == 0) {
            fprintf(out, "\tsub sp, #%d\n", -s32);
            return;
        }
    }
    if (src == T2_SP && t2_is_lo(dst) && s32 > 0 && s32 <= 1020 && (s32 & 3) == 0) {
        fprintf(out, "\tadd %s, sp, #%d\n", gp_name(dst), s32);
        return;
    }
    if (t2_is_lo(dst) && t2_is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            fprintf(out, "\tadds %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            fprintf(out, "\tsubs %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            fprintf(out, "\tadds %s, #%d\n", gp_name(dst), s32);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            fprintf(out, "\tsubs %s, #%d\n", gp_name(dst), -s32);
            return;
        }
    }
    if (s32 > 0 && s32 <= 4095) {
        fprintf(out, "\taddw %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
        return;
    }
    if (s32 < 0 && s32 >= -4095) {
        fprintf(out, "\tsubw %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
        return;
    }
    if (s32 > 0 && t2_is_mod_imm((uint32_t)s32)) {
        fprintf(out, "\tadd.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)(uint32_t)s32);
        return;
    }
    if (s32 < 0) {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        if (t2_is_mod_imm(mag)) {
            fprintf(out, "\tsub.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)mag);
            return;
        }
    }
    if (dst != src && dst != T2_SP) {
        emit_li32(out, dst, (uint32_t)s32);
        fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
        return;
    }
    MPReg tmp = pick_tmp(dst, src);
    emit_li32(out, tmp, (uint32_t)s32);
    fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(tmp));
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    T2AsmCtx *ctx = (T2AsmCtx *)vctx;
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
            const char *d = gp_name(ins->ops[0].u.preg);
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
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
            if (disp >= -255 && disp <= 4095) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(dst), gp_name(base), disp);
            } else if (dst != base) {
                /* Compute effective address directly into dst: zero scratch clobbers during spill reloads! */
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
            if (disp >= -255 && disp <= 4095) {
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
                fprintf(out, "\t%s.w %s, [%s, %s, lsl #%u]\n", mn, gp_name(dst), gp_name(base), gp_name(idx), sh);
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
                fprintf(out, "\t%s.w %s, [%s, %s, lsl #%u]\n", mn, gp_name(src), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_PUSH: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            fputs(((mask & ~0x40FFu) == 0u) ? "\tpush " : "\tpush.w ", out);
            pir_asm_arm32_emit_reg_list(out, mask);
            fputc('\n', out);
            return;
        }

        case MI_T2_POP: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            fputs(((mask & ~0x80FFu) == 0u) ? "\tpop " : "\tpop.w ", out);
            pir_asm_arm32_emit_reg_list(out, mask);
            fputc('\n', out);
            return;
        }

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

        case MI_T2_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tadds %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            } else if (d == a && d != T2_SP && b != T2_SP) {
                fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(b));
            } else if (d == b && d != T2_SP && a != T2_SP) {
                fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(a));
            } else {
                fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_ADDI:
            emit_add_imm32(out, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_T2_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tsubs %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            } else {
                fprintf(out, "\tsub.w %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (t2_is_lo(d) && t2_is_lo(s)) {
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(d), gp_name(s));
            } else {
                fprintf(out, "\trsb.w %s, %s, #0\n", gp_name(d), gp_name(s));
            }
            return;
        }

        case MI_T2_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(other), gp_name(d));
            } else {
                fprintf(out, "\tmul %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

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
        case MI_T2_OR:
        case MI_T2_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                const char *mn = (ins->op == MI_T2_AND) ? "ands"
                               : (ins->op == MI_T2_OR)  ? "orrs" : "eors";
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(other));
            } else {
                const char *mn = (ins->op == MI_T2_AND) ? "and.w"
                               : (ins->op == MI_T2_OR)  ? "orr.w" : "eor.w";
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "uxtb" : "uxtb.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (imm == 0xFFFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "uxth" : "uxth.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\tand.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
                if (t2_is_mod_imm(~imm)) {
                    fprintf(out, "\tbic.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                    return;
                }
                if (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u;
                    uint32_t t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    fprintf(out, "\tubfx %s, %s, #0, #%u\n", gp_name(d), gp_name(s), w);
                    return;
                }
            } else if (ins->op == MI_T2_ORI) {
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\torr.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
                if (t2_is_mod_imm(~imm)) {
                    fprintf(out, "\torn.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                    return;
                }
            } else { /* MI_T2_XORI */
                if (imm == 0xFFFFFFFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "mvns" : "mvn.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\teor.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
            }
            const char *mn = (ins->op == MI_T2_ANDI) ? "and.w"
                           : (ins->op == MI_T2_ORI)  ? "orr.w" : "eor.w";
            MPReg tmp = pick_tmp(d, s);
            emit_li32(out, tmp, imm);
            fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(tmp));
            return;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a && t2_is_lo(d) && t2_is_lo(b)) {
                const char *mn = (ins->op == MI_T2_SHL) ? "lsls"
                               : (ins->op == MI_T2_LSR) ? "lsrs" : "asrs";
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
            } else {
                const char *mn = (ins->op == MI_T2_SHL) ? "lsl.w"
                               : (ins->op == MI_T2_LSR) ? "lsr.w" : "asr.w";
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else if (t2_is_lo(d) && t2_is_lo(s)) {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsls"
                               : (ins->op == MI_T2_LSRI) ? "lsrs" : "asrs";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            } else {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsl.w"
                               : (ins->op == MI_T2_LSRI) ? "lsr.w" : "asr.w";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_T2_EXT: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            bool nar = t2_is_lo(d) && t2_is_lo(s);
            const char *mn = (ins->width == 1u)
                             ? (ins->is_signed ? (nar ? "sxtb" : "sxtb.w") : (nar ? "uxtb" : "uxtb.w"))
                             : (ins->is_signed ? (nar ? "sxth" : "sxth.w") : (nar ? "uxth" : "uxth.w"));
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(s));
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
                    fputs("\tpush.w ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
                const char *dn = gp_name(d), *sn = gp_name(s), *a = gp_name(t0), *b = gp_name(t1);
                if (d != s) fprintf(out, "\tmov %s, %s\n", dn, sn);
                emit_li32(out, t0, 0x55555555u);
                fprintf(out, "\tand.w %s, %s, %s, lsr #1\n", b, a, dn);
                fprintf(out, "\tsub.w %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x33333333u);
                fprintf(out, "\tand.w %s, %s, %s\n", b, dn, a);
                fprintf(out, "\tand.w %s, %s, %s, lsr #2\n", dn, a, dn);
                fprintf(out, "\tadd.w %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x0F0F0F0Fu);
                fprintf(out, "\tadd.w %s, %s, %s, lsr #4\n", dn, dn, dn);
                fprintf(out, "\tand.w %s, %s, %s\n", dn, dn, a);
                emit_li32(out, t0, 0x01010101u);
                fprintf(out, "\tmul %s, %s, %s\n", dn, dn, a);
                fprintf(out, "\tlsr.w %s, %s, #24\n", dn, dn);
                if (save_mask != 0u) {
                    fputs("\tpop.w ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
            }
            return;
        }

        case MI_T2_CMP_SET: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            const char *suf = t2_is_lo(dr) ? "" : ".w";
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
            fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, d);
            fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, d);
            return;
        }

        case MI_T2_CMPI_SET: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            const char *suf = t2_is_lo(dr) ? "" : ".w";
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            emit_cmp_imm32(out, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
            fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, d);
            fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, d);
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
            if (dr == tr) {
                fprintf(out, "\tit eq\n\tmoveq %s, %s\n", d, fv);
            } else if (dr == fr) {
                fprintf(out, "\tit ne\n\tmovne %s, %s\n", d, tv);
            } else {
                fprintf(out, "\tite ne\n\tmovne %s, %s\n\tmoveq %s, %s\n", d, tv, d, fv);
            }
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
            if (dr == tr) {
                fprintf(out, "\tit %s\n\tmov%s %s, %s\n",
                        pir_asm_arm32_cond_str(inv), pir_asm_arm32_cond_str(inv), gp_name(dr), gp_name(fr));
            } else if (dr == fr) {
                fprintf(out, "\tit %s\n\tmov%s %s, %s\n",
                        pir_asm_arm32_cond_str(cc), pir_asm_arm32_cond_str(cc), gp_name(dr), gp_name(tr));
            } else {
                fprintf(out, "\tite %s\n\tmov%s %s, %s\n\tmov%s %s, %s\n",
                        pir_asm_arm32_cond_str(cc),
                        pir_asm_arm32_cond_str(cc), gp_name(dr), gp_name(tr),
                        pir_asm_arm32_cond_str(inv), gp_name(dr), gp_name(fr));
            }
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
                fprintf(out, "\tpush.w {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvldr.64 d%u, [%s]\n", t2_reg_num(dst), gp_name(tmp));
                else      fprintf(out, "\tvldr.32 s%u, [%s]\n", t2_s_lo(dst), gp_name(tmp));
                fprintf(out, "\tpop.w {%s}\n", gp_name(tmp));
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
                fprintf(out, "\tpush.w {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvstr.64 d%u, [%s]\n", t2_reg_num(src), gp_name(tmp));
                else      fprintf(out, "\tvstr.32 s%u, [%s]\n", t2_s_lo(src), gp_name(tmp));
                fprintf(out, "\tpop.w {%s}\n", gp_name(tmp));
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
            const char *vimm = t2_vfp_imm_str(bits, ins->width == 8u);
            if (vimm) {
                if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, #%s\n", t2_reg_num(d), vimm);
                else                  fprintf(out, "\tvmov.f32 s%u, #%s\n", t2_s_lo(d), vimm);
                return;
            }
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
                /* ONE: !VS && NE */
                fprintf(out, "\tmov.w %s, #0\n", d);
                fprintf(out, "\tit vc\n\tmovvc.w %s, #1\n", d);
                fprintf(out, "\tit eq\n\tmoveq.w %s, #0\n", d);
            } else if (ins->aux_id == 1u) {
                /* UEQ (or unord_true): VS || cc */
                MCond cc = ins->ops[3].u.cond;
                fprintf(out, "\tmov.w %s, #0\n", d);
                fprintf(out, "\tit vs\n\tmovvs.w %s, #1\n", d);
                fprintf(out, "\tit %s\n\tmov%s.w %s, #1\n", pir_asm_arm32_cond_str(cc), pir_asm_arm32_cond_str(cc), d);
            } else {
                MCond cc = ins->ops[3].u.cond;
                MCond inv = pir_asm_invert_cond(cc);
                fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
                fprintf(out, "\tmov%s.w %s, #1\n", pir_asm_arm32_cond_str(cc), d);
                fprintf(out, "\tmov%s.w %s, #0\n", pir_asm_arm32_cond_str(inv), d);
            }
            return;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (tv == fv) {
                if (d != tv) {
                    if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                    else                  fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(tv));
                }
                return;
            }
            fprintf(out, "\tcmp %s, #0\n", gp_name(c));
            if (d == tv) {
                fprintf(out, "\tit eq\n");
                if (ins->width == 8u) fprintf(out, "\tvmoveq.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(fv));
                else                  fprintf(out, "\tvmoveq.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(fv));
            } else if (d == fv) {
                fprintf(out, "\tit ne\n");
                if (ins->width == 8u) fprintf(out, "\tvmovne.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                else                  fprintf(out, "\tvmovne.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(tv));
            } else {
                fprintf(out, "\tite ne\n");
                if (ins->width == 8u) {
                    fprintf(out, "\tvmovne.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                    fprintf(out, "\tvmoveq.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(fv));
                } else {
                    fprintf(out, "\tvmovne.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(tv));
                    fprintf(out, "\tvmoveq.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(fv));
                }
            }
            return;
        }

        case MI_T2_DMB:
            fprintf(out, "\tdmb ish\n");
            return;

        case MI_T2_ATOMIC_LD: {
            const char *mn = (ins->width == 1u) ? "ldrb.w" : (ins->width == 2u) ? "ldrh.w" : "ldr.w";
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_ST: {
            const char *mn = (ins->width == 1u) ? "strb.w" : (ins->width == 2u) ? "strh.w" : "str.w";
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
                case PIR_RMW_ADD:  fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_SUB:  fprintf(out, "\tsub.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_AND:  fprintf(out, "\tand.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_OR:   fprintf(out, "\torr.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_XOR:  fprintf(out, "\teor.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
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
            fprintf(out, "\tmov.w %s, #1\n", gp_name(d_ok));
            fprintf(out, "\tb %scas_done_%u\n", lp, seq);
            fprintf(out, "%scas_fail_%u:\n", lp, seq);
            fprintf(out, "\tclrex\n");
            fprintf(out, "\tmov.w %s, #0\n", gp_name(d_ok));
            fprintf(out, "%scas_done_%u:\n", lp, seq);
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_B:
            fprintf(out, "\tb.w %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_T2_BC: {
            MCond cc = ins->ops[2].u.cond;
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tb%s.w %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BCI: {
            MCond cc = ins->ops[2].u.cond;
            emit_cmp_imm32(out, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            fprintf(out, "\tb%s.w %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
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
            fprintf(out, "\tb%s.w %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\ttst.w %s, #%u\n", gp_name(lhs), (unsigned)imm);
                } else {
                    MPReg tmp = pick_tmp(lhs, lhs);
                    emit_li32(out, tmp, imm);
                    fprintf(out, "\ttst.w %s, %s\n", gp_name(lhs), gp_name(tmp));
                }
            } else {
                MPReg rhs = ins->ops[1].u.preg;
                fprintf(out, "\t%s %s, %s\n", (t2_is_lo(lhs) && t2_is_lo(rhs)) ? "tst" : "tst.w",
                        gp_name(lhs), gp_name(rhs));
            }
            fprintf(out, "\tb%s.w %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            fprintf(out, "\tcmp %s, #0\n", gp_name(ins->ops[0].u.preg));
            fprintf(out, "\t%s.w %sF%u_B%u\n", (ins->op == MI_T2_BR_NZ) ? "bne" : "beq",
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
            MPReg tmp = pick_tmp(idx, idx);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (jt->num_entries <= 255u) {
                fprintf(out, "\tcmp %s, #%u\n", gp_name(idx), jt->num_entries);
            } else {
                emit_li32(out, tmp, jt->num_entries);
                fprintf(out, "\tcmp %s, %s\n", gp_name(idx), gp_name(tmp));
            }
            fprintf(out, "\tbhs.w %sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "\tadr.w %s, %sF%u_JT%u\n", gp_name(tmp), lp, mf->fn_index, jtid);
            fprintf(out, "\tldr.w pc, [%s, %s, lsl #2]\n", gp_name(tmp), gp_name(idx));
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u + 1\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_T2_RET:
            fprintf(out, "\tbx lr\n");
            return;

        case MI_T2_TRAP:
            fprintf(out, "\tbl __pir_t2_trap\n");
            return;

        default:
            pir_asm_unexpected_op("thumb2", ins->op);
    }
}

static bool t2_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    T2AsmCtx *ctx = (T2AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "%", pir_asm_arm32_needs_sym_quote);

    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_T2_B, false, emit_inst, ctx);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_thumb2_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    T2AsmCtx *ctx = (T2AsmCtx *)calloc(1u, sizeof(T2AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, t2_emit_function);
    ctx->base.header_prefix = target->caps.has_hw_fp
        ? "@ Generated by pirc (ARM Thumb-2 ARMv7E-M FPv5-D16)\n\t.syntax unified\n\t.arch armv7e-m\n\t.fpu fpv5-d16\n\t.thumb\n"
        : "@ Generated by pirc (ARM Thumb-2 ARMv7-M soft-float)\n\t.syntax unified\n\t.arch armv7-m\n\t.thumb\n";
}

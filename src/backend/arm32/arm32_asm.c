/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM 32-bit (ARMv7-A A32 + IDIV + VFPv3-D16 / soft-float) ELF Assembly Emitter.
 *
 * Emits unified ARM A32 syntax (.syntax unified, .arm) compatible with
 * LLVM-MC (clang --target=armv7-unknown-eabihf / armv7-unknown-linux-gnueabihf) and GNU as.
 */

#include "backend/asm_common.h"
#include "backend/arm32/arm32_common.h"
#include "backend/backend.h"
#include "target/target.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    bool           *blk_skip;
    uint32_t        cur_blk;
    uint32_t        local_lbl_seq;
    uint32_t        lit_count;
    uint32_t        lit_est_bytes;
} Arm32AsmCtx;

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static MPReg pick_tmp(MPReg avoid1, MPReg avoid2) {
    return arm32_pick_tmp(avoid1, avoid2);
}

static const char *arm32_shift_name(uint32_t aux_id) {
    switch (aux_id) {
        case 1u: return "lsl";
        case 2u: return "lsr";
        case 3u: return "asr";
        case 4u: return "ror";
        default: return NULL;
    }
}

static uint32_t redir_blk(const Arm32AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void note_lit(Arm32AsmCtx *ctx) {
    ctx->lit_count++;
    ctx->lit_est_bytes += 8u;
}

static void maybe_flush_ltorg(Arm32AsmCtx *ctx, bool after_uncond, bool force) {
    if (ctx->lit_count == 0u) return;
    uint32_t thresh = after_uncond ? 1600u : 2400u;
    if (!force && ctx->lit_est_bytes < thresh) return;
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (after_uncond) {
        fprintf(out, "\t.p2align 2\n\t.ltorg\n");
    } else {
        uint32_t seq = ctx->local_lbl_seq++;
        fprintf(out, "\tb %slt_%u\n\t.p2align 2\n\t.ltorg\n%slt_%u:\n", lp, seq, lp, seq);
    }
    ctx->lit_count     = 0u;
    ctx->lit_est_bytes = 0u;
}

static void emit_dmb(Arm32AsmCtx *ctx) {
    FILE *out = ctx->base.out;
    PirArmIsa isa = pir_arm_effective_isa(ctx->base.target);
    if (isa == PIR_ARM_ISA_V6) {
        fprintf(out, "\tmov r12, #0\n\tmcr p15, 0, r12, c7, c10, 5\n");
    } else if (isa == PIR_ARM_ISA_V5TE) {
        fprintf(out, "\tmov r12, #0\n\tmcr p15, 0, r12, c7, c10, 4\n");
    } else if (isa == PIR_ARM_ISA_V4T) {
        fprintf(out, "\tmov r0, r0\n");
    } else {
        fprintf(out, "\tdmb ish\n");
    }
}

static void emit_li32(Arm32AsmCtx *ctx, MPReg dst, uint32_t val) {
    FILE *out = ctx->base.out;
    const char *d = gp_name(dst);
    if (arm32_is_imm12(val)) {
        fprintf(out, "\tmov %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (arm32_is_imm12(~val)) {
        fprintf(out, "\tmvn %s, #%u\n", d, (unsigned)(~val));
        return;
    }
    if (pir_arm_has_movw_movt(ctx->base.target)) {
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
        fprintf(out, "\tmovw %s, #%u\n", d, (unsigned)lo);
        if (hi != 0u) {
            fprintf(out, "\tmovt %s, #%u\n", d, (unsigned)hi);
        }
        return;
    }
    uint32_t a = 0u, b = 0u;
    if (arm32_split_imm12_pair(val, &a, &b)) {
        fprintf(out, "\tmov %s, #%u\n", d, (unsigned)a);
        fprintf(out, "\torr %s, %s, #%u\n", d, d, (unsigned)b);
        return;
    }
    if (arm32_split_imm12_pair(~val, &a, &b)) {
        fprintf(out, "\tmvn %s, #%u\n", d, (unsigned)a);
        fprintf(out, "\tbic %s, %s, #%u\n", d, d, (unsigned)b);
        return;
    }
    fprintf(out, "\tldr %s, =0x%08" PRIx32 "\n", d, val);
    note_lit(ctx);
}

static void emit_cmp_imm32(Arm32AsmCtx *ctx, MPReg lhs, uint32_t imm) {
    FILE *out = ctx->base.out;
    if (arm32_is_imm12(imm)) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
    } else if (imm != 0u && arm32_is_imm12(0u - imm)) {
        fprintf(out, "\tcmn %s, #%u\n", gp_name(lhs), (unsigned)(0u - imm));
    } else {
        MPReg tmp = pick_tmp(lhs, lhs);
        emit_li32(ctx, tmp, imm);
        fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(tmp));
    }
}

static void emit_add_imm32(Arm32AsmCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    FILE *out = ctx->base.out;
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
        emit_li32(ctx, dst, (uint32_t)s32);
        fprintf(out, "\tadd %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
        return;
    }
    MPReg tmp = pick_tmp(dst, src);
    emit_li32(ctx, tmp, (uint32_t)s32);
    fprintf(out, "\tadd %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(tmp));
}

static const char *arm32_ld_mn(const MInst *ins) {
    return (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
         : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh") : "ldr";
}

static const char *arm32_st_mn(const MInst *ins) {
    return (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
}

/* Emit comparison for a conditional branch MIR instruction, returning condition in *out_cc. */
static void arm32_emit_cond_cmp(Arm32AsmCtx *ctx, const MInst *ins, MCond *out_cc) {
    FILE *out = ctx->base.out;
    switch ((unsigned)ins->op) {
        case MI_T2_BC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t hi_imm = (uint32_t)ins->ops[5].u.imm;
                    if (arm32_is_imm12(hi_imm)) {
                        fprintf(out, "\tcmp %s, #%u\n", gp_name(ins->ops[4].u.preg), (unsigned)hi_imm);
                    } else if (hi_imm != 0u && arm32_is_imm12(0u - hi_imm)) {
                        fprintf(out, "\tcmn %s, #%u\n", gp_name(ins->ops[4].u.preg), (unsigned)(0u - hi_imm));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[0].u.preg);
                        emit_li32(ctx, tmp, hi_imm);
                        fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[4].u.preg), gp_name(tmp));
                    }
                } else {
                    fprintf(out, "\tcmp %s, %s\n",
                            gp_name(ins->ops[4].u.preg), gp_name(ins->ops[5].u.preg));
                }
                if (ins->ops[1].kind == MOP_IMM) {
                    uint32_t lo_imm = (uint32_t)ins->ops[1].u.imm;
                    if (arm32_is_imm12(lo_imm)) {
                        fprintf(out, "\tcmpeq %s, #%u\n", gp_name(ins->ops[0].u.preg), (unsigned)lo_imm);
                    } else if (lo_imm != 0u && arm32_is_imm12(0u - lo_imm)) {
                        fprintf(out, "\tcmneq %s, #%u\n", gp_name(ins->ops[0].u.preg), (unsigned)(0u - lo_imm));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, lo_imm);
                        fprintf(out, "\tcmpeq %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(tmp));
                    }
                } else {
                    fprintf(out, "\tcmpeq %s, %s\n",
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
            } else if (ins->aux_id == 2u && ins->op_count == 6u) {
                if (ins->ops[1].kind == MOP_IMM) {
                    uint32_t lo_imm = (uint32_t)ins->ops[1].u.imm;
                    if (arm32_is_imm12(lo_imm)) {
                        fprintf(out, "\tcmp %s, #%u\n", gp_name(ins->ops[0].u.preg), (unsigned)lo_imm);
                    } else if (lo_imm != 0u && arm32_is_imm12(0u - lo_imm)) {
                        fprintf(out, "\tcmn %s, #%u\n", gp_name(ins->ops[0].u.preg), (unsigned)(0u - lo_imm));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, lo_imm);
                        fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(tmp));
                    }
                } else {
                    fprintf(out, "\tcmp %s, %s\n",
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t hi_imm = (uint32_t)ins->ops[5].u.imm;
                    if (arm32_is_imm12(hi_imm)) {
                        fprintf(out, "\tsbcs r12, %s, #%u\n", gp_name(ins->ops[4].u.preg), (unsigned)hi_imm);
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, hi_imm);
                        fprintf(out, "\tsbcs r12, %s, %s\n", gp_name(ins->ops[4].u.preg), gp_name(tmp));
                    }
                } else {
                    fprintf(out, "\tsbcs r12, %s, %s\n",
                            gp_name(ins->ops[4].u.preg), gp_name(ins->ops[5].u.preg));
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;
        case MI_T2_BCI:
            *out_cc = ins->ops[2].u.cond;
            emit_cmp_imm32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;
        case MI_T2_FBC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_lo(ins->ops[0].u.preg), t2_s_lo(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            return;
        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            *out_cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (arm32_is_imm12(imm)) {
                    fprintf(out, "\ttst %s, #%u\n", gp_name(lhs), (unsigned)imm);
                } else {
                    MPReg tmp = pick_tmp(lhs, lhs);
                    emit_li32(ctx, tmp, imm);
                    fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(tmp));
                }
            } else {
                fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(ins->ops[1].u.preg));
            }
            return;
        }
        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            *out_cc = (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ;
            fprintf(out, "\tcmp %s, #0\n", gp_name(ins->ops[0].u.preg));
            return;
        default:
            *out_cc = MCOND_EQ;
            return;
    }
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
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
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
            if (ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(target)) {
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
                if (off != 0) emit_add_imm32(ctx, rd, rd, off);
                return;
            }
            if (!pir_arm_has_movw_movt(target)) {
                fprintf(out, "\tldr %s, =", d);
                pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
                if (off > 0) fprintf(out, "+%" PRId64, off);
                else if (off < 0) fprintf(out, "%" PRId64, off);
                fputc('\n', out);
                note_lit(ctx);
                return;
            }
            /* ARM ELF32 SHT_REL R_ARM_MOVW_ABS_NC / R_ARM_MOVT_ABS take a signed 16-bit
             * implicit addend in imm16. Split offsets outside [-32768, 32767]. */
            int64_t inline_off = (off >= -32768 && off <= 32767) ? off : 0;
            int64_t rem_off    = (off >= -32768 && off <= 32767) ? 0 : off;
            fprintf(out, "\tmovw %s, :lower16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
            else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
            fputc('\n', out);
            fprintf(out, "\tmovt %s, :upper16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
            else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
            fputc('\n', out);
            if (rem_off != 0) emit_add_imm32(ctx, rd, rd, rem_off);
            return;
        }

        case MI_T2_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = arm32_ld_mn(ins);
            int64_t lim = (ins->width == 2u || (ins->width == 1u && ins->is_signed)) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(dst), gp_name(base), disp);
            } else if (dst != base) {
                emit_add_imm32(ctx, dst, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(dst));
            } else {
                MPReg tmp = pick_tmp(dst, base);
                emit_add_imm32(ctx, tmp, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(tmp));
            }
            return;
        }

        case MI_T2_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = arm32_st_mn(ins);
            int64_t lim = (ins->width == 2u) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(src), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(src, base);
                emit_add_imm32(ctx, tmp, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(tmp));
            }
            return;
        }

        case MI_T2_LD_IDX: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = arm32_ld_mn(ins);
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(dst), gp_name(base), gp_name(idx));
            } else if (ins->width == 2u || (ins->width == 1u && ins->is_signed)) {
                /* ARM32 ldrh/ldrsh/ldrsb do not support shifted register index. */
                MPReg tmp = (dst != base && dst != idx) ? dst : pick_tmp(base, idx);
                fprintf(out, "\tadd %s, %s, %s, lsl #%u\n",
                        gp_name(tmp), gp_name(base), gp_name(idx), sh);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(tmp));
            } else {
                fprintf(out, "\t%s %s, [%s, %s, lsl #%u]\n", mn, gp_name(dst), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_ST_IDX: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = arm32_st_mn(ins);
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(src), gp_name(base), gp_name(idx));
            } else if (ins->width == 2u) {
                /* ARM32 strh does not support shifted register index. */
                MPReg tmp = MREG_NONE;
                if (T2_R12 != src && T2_R12 != base && T2_R12 != idx) tmp = T2_R12;
                else if (T2_R11 != src && T2_R11 != base && T2_R11 != idx) tmp = T2_R11;
                else if (T2_R10 != src && T2_R10 != base && T2_R10 != idx) tmp = T2_R10;
                if (tmp != MREG_NONE) {
                    fprintf(out, "\tadd %s, %s, %s, lsl #%u\n",
                            gp_name(tmp), gp_name(base), gp_name(idx), sh);
                    fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(tmp));
                } else {
                    fprintf(out, "\tpush {r0}\n");
                    fprintf(out, "\tadd r0, %s, %s, lsl #%u\n", gp_name(base), gp_name(idx), sh);
                    fprintf(out, "\t%s %s, [r0]\n", mn, gp_name(src));
                    fprintf(out, "\tpop {r0}\n");
                }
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
            if (((uint32_t)ins->ops[0].u.imm & (1u << 15u)) != 0u) {
                maybe_flush_ltorg(ctx, true, false);
            }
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
            emit_add_imm32(ctx, T2_SP, T2_SP, ins->ops[0].u.imm);
            return;

        case MI_T2_ADD: {
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg, blo = ins->ops[3].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                fprintf(out, "\tadds %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tadc %s, %s, #%u\n", gp_name(dhi), gp_name(ahi),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tadc %s, %s, %s\n",
                            gp_name(dhi), gp_name(ahi), gp_name(ins->ops[5].u.preg));
                }
                return;
            }
            const char *sh = arm32_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tadd %s, %s, %s, %s #%u\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        gp_name(ins->ops[2].u.preg), sh, (unsigned)ins->aux_width);
            } else {
                fprintf(out, "\tadd %s, %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        gp_name(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_T2_ADDI: {
            if (ins->aux_id == 1u) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                if (arm32_is_imm12(imm)) {
                    fprintf(out, "\trsb %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                } else {
                    MPReg tmp = pick_tmp(d, s);
                    emit_li32(ctx, tmp, imm);
                    fprintf(out, "\tsub %s, %s, %s\n", gp_name(d), gp_name(tmp), gp_name(s));
                }
                return;
            }
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;
        }

        case MI_T2_SUB: {
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg, blo = ins->ops[3].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                fprintf(out, "\tsubs %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tsbc %s, %s, #%u\n", gp_name(dhi), gp_name(ahi),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tsbc %s, %s, %s\n",
                            gp_name(dhi), gp_name(ahi), gp_name(ins->ops[5].u.preg));
                }
                return;
            }
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                fprintf(out, "\trsb %s, %s, %s, lsl #%u\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        gp_name(ins->ops[2].u.preg), (unsigned)ins->aux_width);
                return;
            }
            const char *sh = arm32_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tsub %s, %s, %s, %s #%u\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        gp_name(ins->ops[2].u.preg), sh, (unsigned)ins->aux_width);
            } else {
                fprintf(out, "\tsub %s, %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        gp_name(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_T2_NEG:
            fprintf(out, "\trsb %s, %s, #0\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_MUL: {
            MPReg rd = ins->ops[0].u.preg, rn = ins->ops[1].u.preg, rm = ins->ops[2].u.preg;
            if (ins->aux_id != 1u && !pir_arm_has_sxt_uxt(target) && rd == rn) {
                if (rd != rm) {
                    MPReg sw = rn; rn = rm; rm = sw;
                } else {
                    MPReg tmp = pick_tmp(rd, rd);
                    fprintf(out, "\tmov %s, %s\n", gp_name(tmp), gp_name(rn));
                    rn = tmp;
                }
            }
            fprintf(out, "\t%s %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "smmul" : "mul",
                    gp_name(rd), gp_name(rn), gp_name(rm));
            return;
        }

        case MI_T2_MLA: {
            MPReg rd = ins->ops[0].u.preg, rn = ins->ops[1].u.preg;
            MPReg rm = ins->ops[2].u.preg, ra = ins->ops[3].u.preg;
            if (ins->aux_id != 1u && !pir_arm_has_sxt_uxt(target) && rd == rn) {
                if (rd != rm) {
                    MPReg sw = rn; rn = rm; rm = sw;
                } else {
                    MPReg tmp = pick_tmp(rd, ra);
                    fprintf(out, "\tmov %s, %s\n", gp_name(tmp), gp_name(rn));
                    rn = tmp;
                }
            }
            fprintf(out, "\t%s %s, %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "smlabb" : "mla",
                    gp_name(rd), gp_name(rn), gp_name(rm), gp_name(ra));
            return;
        }

        case MI_T2_MLS:
            fprintf(out, "\tmls %s, %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            MPReg real_dlo = (dlo == dhi) ? pick_tmp(dhi, lhs) : dlo;
            if (!pir_arm_has_sxt_uxt(target) && (lhs == real_dlo || lhs == dhi)) {
                if (rhs != real_dlo && rhs != dhi) {
                    MPReg sw = lhs; lhs = rhs; rhs = sw;
                } else {
                    MPReg tmp = pick_tmp(real_dlo, dhi);
                    fprintf(out, "\tmov %s, %s\n", gp_name(tmp), gp_name(lhs));
                    lhs = tmp;
                }
            }
            fprintf(out, "\t%s %s, %s, %s, %s\n",
                    ins->is_signed ? "smull" : "umull",
                    gp_name(real_dlo), gp_name(dhi), gp_name(lhs), gp_name(rhs));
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
            const char *sh = arm32_shift_name(ins->aux_id);
            const char *mn = (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) ? "bic"
                           : (ins->op == MI_T2_AND) ? "and"
                           : (ins->op == MI_T2_OR)  ? "orr" : "eor";
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\t%s %s, %s, %s, %s #%u\n",
                        mn, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else {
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
                if (imm == 0xFFu && pir_arm_has_sxt_uxt(target)) {
                    fprintf(out, "\tuxtb %s, %s\n", gp_name(d), gp_name(s));
                    return;
                }
                if (imm == 0xFFFFu) {
                    if (pir_arm_has_sxt_uxt(target)) {
                        fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(s));
                    } else {
                        fprintf(out, "\tlsl %s, %s, #16\n\tlsr %s, %s, #16\n",
                                gp_name(d), gp_name(s), gp_name(d), gp_name(d));
                    }
                    return;
                }
                if (arm32_is_imm12(imm)) {
                    fprintf(out, "\tand %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
                if (arm32_is_imm12(~imm)) {
                    fprintf(out, "\tbic %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                    return;
                }
                if (pir_arm_has_ubfx(target) && imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u, t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    fprintf(out, "\tubfx %s, %s, #0, #%u\n", gp_name(d), gp_name(s), w);
                    return;
                }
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
                emit_li32(ctx, tmp, imm);
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(tmp));
            }
            return;
        }

        case MI_T2_SHL:
            fprintf(out, "\tlsl %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_LSR:
            fprintf(out, "\t%s %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "ror" : "lsr",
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
                const char *mn = (ins->op == MI_T2_LSRI && ins->aux_id == 1u) ? "ror"
                               : (ins->op == MI_T2_SHLI) ? "lsl"
                               : (ins->op == MI_T2_LSRI) ? "lsr" : "asr";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_T2_EXT: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (pir_arm_has_sxt_uxt(target)) {
                const char *mn = (ins->width == 1u) ? (ins->is_signed ? "sxtb" : "uxtb")
                                                    : (ins->is_signed ? "sxth" : "uxth");
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(s));
            } else if (ins->width == 1u && !ins->is_signed) {
                fprintf(out, "\tand %s, %s, #255\n", gp_name(d), gp_name(s));
            } else if (ins->width == 1u && ins->is_signed) {
                fprintf(out, "\tlsl %s, %s, #24\n\tasr %s, %s, #24\n",
                        gp_name(d), gp_name(s), gp_name(d), gp_name(d));
            } else if (ins->is_signed) {
                fprintf(out, "\tlsl %s, %s, #16\n\tasr %s, %s, #16\n",
                        gp_name(d), gp_name(s), gp_name(d), gp_name(d));
            } else {
                fprintf(out, "\tlsl %s, %s, #16\n\tlsr %s, %s, #16\n",
                        gp_name(d), gp_name(s), gp_name(d), gp_name(d));
            }
            return;
        }

        case MI_T2_BITOP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 0u) {
                fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 1u) {
                if (pir_arm_has_rbit(target)) {
                    fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
                    fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(d));
                } else {
                    MPReg tmp = pick_tmp(d, s);
                    const char *tn = gp_name(tmp), *sn = gp_name(s), *dn = gp_name(d);
                    fprintf(out, "\trsb %s, %s, #0\n", tn, sn);
                    fprintf(out, "\tand %s, %s, %s\n", tn, sn, tn);
                    fprintf(out, "\tclz %s, %s\n", tn, tn);
                    fprintf(out, "\tcmp %s, #0\n", sn);
                    fprintf(out, "\trsb %s, %s, #31\n", dn, tn);
                    fprintf(out, "\tmoveq %s, #32\n", dn);
                }
            } else if (ins->aux_id == 2u) {
                if (ins->width == 2u) {
                    fprintf(out, "\trev16 %s, %s\n", gp_name(d), gp_name(s));
                    fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(d));
                } else {
                    fprintf(out, "\trev %s, %s\n", gp_name(d), gp_name(s));
                }
            } else if (ins->aux_id == 3u) {
                fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 5u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                fprintf(out, "\tubfx %s, %s, #%u, #%u\n",
                        gp_name(d), gp_name(s), imm & 0xFFu, (imm >> 8u) & 0xFFu);
            } else if (ins->aux_id == 6u) {
                fprintf(out, "\tusat %s, #%u, %s\n",
                        gp_name(d), (unsigned)(uint32_t)ins->ops[2].u.imm, gp_name(s));
            } else if (ins->aux_id == 7u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t sat = imm & 0xFFu;
                uint32_t sh  = (imm >> 8u) & 0xFFu;
                if (sh > 0u) {
                    fprintf(out, "\tssat %s, #%u, %s, asr #%u\n", gp_name(d), sat, gp_name(s), sh);
                } else {
                    fprintf(out, "\tssat %s, #%u, %s\n", gp_name(d), sat, gp_name(s));
                }
            } else {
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
                emit_li32(ctx, t0, 0x55555555u);
                fprintf(out, "\tand %s, %s, %s, lsr #1\n", b, a, dn);
                fprintf(out, "\tsub %s, %s, %s\n", dn, dn, b);
                emit_li32(ctx, t0, 0x33333333u);
                fprintf(out, "\tand %s, %s, %s\n", b, dn, a);
                fprintf(out, "\tand %s, %s, %s, lsr #2\n", dn, a, dn);
                fprintf(out, "\tadd %s, %s, %s\n", dn, dn, b);
                emit_li32(ctx, t0, 0x0F0F0F0Fu);
                fprintf(out, "\tadd %s, %s, %s, lsr #4\n", dn, dn, dn);
                fprintf(out, "\tand %s, %s, %s\n", dn, dn, a);
                emit_li32(ctx, t0, 0x01010101u);
                fprintf(out, "\tmul %s, %s, %s\n", dn, a, dn);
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
            emit_cmp_imm32(ctx, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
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
            const MOperand *top = &ins->ops[3], *fop = &ins->ops[4];
            MCond cc = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            bool same_arms = (top->kind == fop->kind) &&
                             (top->kind == MOP_IMM ? (top->u.imm == fop->u.imm)
                                                   : (top->u.preg == fop->u.preg));
            if (same_arms) {
                if (top->kind == MOP_IMM) {
                    emit_li32(ctx, dr, (uint32_t)top->u.imm);
                } else if (dr != top->u.preg) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(dr), gp_name(top->u.preg));
                }
                return;
            }
            if (ins->aux_id2 == 1u) {
                if (ins->ops[2].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                    if (arm32_is_imm12(imm)) {
                        fprintf(out, "\ttst %s, #%u\n", gp_name(lhs), (unsigned)imm);
                    } else {
                        MPReg tmp = pick_tmp(lhs, lhs);
                        emit_li32(ctx, tmp, imm);
                        fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(tmp));
                    }
                } else {
                    fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(ins->ops[2].u.preg));
                }
            } else if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(ins->ops[2].u.preg));
            }
            const char *cs = pir_asm_arm32_cond_str(cc);
            const char *is = pir_asm_arm32_cond_str(inv);
            if (top->kind == MOP_IMM) {
                uint32_t imm = (uint32_t)top->u.imm;
                if (arm32_is_imm12(imm)) fprintf(out, "\tmov%s %s, #%u\n", cs, gp_name(dr), (unsigned)imm);
                else                     fprintf(out, "\tmvn%s %s, #%u\n", cs, gp_name(dr), (unsigned)(~imm));
            } else if (dr != top->u.preg) {
                fprintf(out, "\tmov%s %s, %s\n", cs, gp_name(dr), gp_name(top->u.preg));
            }
            if (fop->kind == MOP_IMM) {
                uint32_t imm = (uint32_t)fop->u.imm;
                if (arm32_is_imm12(imm)) fprintf(out, "\tmov%s %s, #%u\n", is, gp_name(dr), (unsigned)imm);
                else                     fprintf(out, "\tmvn%s %s, #%u\n", is, gp_name(dr), (unsigned)(~imm));
            } else if (dr != fop->u.preg) {
                fprintf(out, "\tmov%s %s, %s\n", is, gp_name(dr), gp_name(fop->u.preg));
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
                fprintf(out, "\tpush {%s}\n", gp_name(tmp));
                emit_add_imm32(ctx, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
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
                emit_add_imm32(ctx, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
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
                emit_li32(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                emit_li32(ctx, T2_R11, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                fprintf(out, "\tvmov d%u, r12, r11\n", t2_reg_num(d));
            } else {
                emit_li32(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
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
            emit_dmb(ctx);
            return;

        case MI_T2_ATOMIC_LD: {
            const char *mn = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            emit_dmb(ctx);
            return;
        }

        case MI_T2_ATOMIC_ST: {
            const char *mn = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            emit_dmb(ctx);
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            emit_dmb(ctx);
            return;
        }

        case MI_T2_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            MPReg t_nv = T2_R12, t_st = T2_R11;
            if (!pir_arm_has_ldrex(target)) {
                /* ARMv4T / ARMv5TE: CPSR IRQ/FIQ-masked critical section */
                const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
                const char *stm = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
                fprintf(out, "\tmrs r10, cpsr\n\torr r11, r10, #0xC0\n\tmsr cpsr_c, r11\n");
                fprintf(out, "\t%s %s, [%s]\n", ldm, gp_name(d), gp_name(p));
                switch ((PirRmwOp)ins->aux_id) {
                    case PIR_RMW_XCHG: fprintf(out, "\tmov r12, %s\n", gp_name(v)); break;
                    case PIR_RMW_ADD:  fprintf(out, "\tadd r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_OR:   fprintf(out, "\torr r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_XOR:  fprintf(out, "\teor r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\t%s r12, [%s]\n", stm, gp_name(p));
                fprintf(out, "\tmsr cpsr_c, r10\n");
                return;
            }
            if (!pir_arm_has_ldrex_subword(target) && ins->width < 4u) {
                /* Base ARMv6: word-aligned 32-bit ldrex/strex for 1B/2B */
                uint32_t seq = ctx->local_lbl_seq++;
                const char *uxt = (ins->width == 1u) ? "uxtb" : "uxth";
                emit_dmb(ctx);
                fprintf(out, "\tpush {r5, r6}\n");
                fprintf(out, "\tbic r10, %s, #3\n", gp_name(p));
                fprintf(out, "\tand r11, %s, #3\n", gp_name(p));
                fprintf(out, "\tlsl r11, r11, #3\n");
                if (ins->width == 1u) {
                    fprintf(out, "\tmov r5, #255\n");
                } else {
                    fprintf(out, "\tmov r5, #255\n\torr r5, r5, #65280\n");
                }
                fprintf(out, "\tlsl r5, r5, r11\n");
                fprintf(out, "%srmw_%u:\n", lp, seq);
                fprintf(out, "\tldrex r6, [r10]\n");
                fprintf(out, "\tlsr %s, r6, r11\n", gp_name(d));
                fprintf(out, "\t%s %s, %s\n", uxt, gp_name(d), gp_name(d));
                switch ((PirRmwOp)ins->aux_id) {
                    case PIR_RMW_XCHG: fprintf(out, "\tmov r12, %s\n", gp_name(v)); break;
                    case PIR_RMW_ADD:  fprintf(out, "\tadd r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_OR:   fprintf(out, "\torr r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_XOR:  fprintf(out, "\teor r12, %s, %s\n", gp_name(d), gp_name(v)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\t%s r12, r12\n", uxt);
                fprintf(out, "\tbic r6, r6, r5\n");
                fprintf(out, "\torr r6, r6, r12, lsl r11\n");
                fprintf(out, "\tstrex r12, r6, [r10]\n");
                fprintf(out, "\tcmp r12, #0\n");
                fprintf(out, "\tbne %srmw_%u\n", lp, seq);
                fprintf(out, "\tpop {r5, r6}\n");
                emit_dmb(ctx);
                return;
            }
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            emit_dmb(ctx);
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
            emit_dmb(ctx);
            return;
        }

        case MI_T2_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            if (!pir_arm_has_ldrex(target)) {
                /* ARMv4T / ARMv5TE: CPSR IRQ/FIQ-masked CAS */
                const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
                const char *stq = (ins->width == 1u) ? "strbeq" : (ins->width == 2u) ? "strheq" : "streq";
                fprintf(out, "\tmrs r10, cpsr\n\torr r11, r10, #0xC0\n\tmsr cpsr_c, r11\n");
                fprintf(out, "\t%s %s, [%s]\n", ldm, gp_name(d_old), gp_name(p));
                fprintf(out, "\tcmp %s, %s\n", gp_name(d_old), gp_name(exp));
                fprintf(out, "\t%s %s, [%s]\n", stq, gp_name(des), gp_name(p));
                fprintf(out, "\tmoveq %s, #1\n\tmovne %s, #0\n", gp_name(d_ok), gp_name(d_ok));
                fprintf(out, "\tmsr cpsr_c, r10\n");
                return;
            }
            if (!pir_arm_has_ldrex_subword(target) && ins->width < 4u) {
                /* Base ARMv6: word-aligned 32-bit ldrex/strex CAS for 1B/2B */
                uint32_t seq = ctx->local_lbl_seq++;
                const char *uxt = (ins->width == 1u) ? "uxtb" : "uxth";
                emit_dmb(ctx);
                fprintf(out, "\tpush {r5, r6}\n");
                fprintf(out, "\tbic r10, %s, #3\n", gp_name(p));
                fprintf(out, "\tand r11, %s, #3\n", gp_name(p));
                fprintf(out, "\tlsl r11, r11, #3\n");
                if (ins->width == 1u) {
                    fprintf(out, "\tmov r5, #255\n");
                } else {
                    fprintf(out, "\tmov r5, #255\n\torr r5, r5, #65280\n");
                }
                fprintf(out, "\tlsl r5, r5, r11\n");
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tldrex r6, [r10]\n");
                fprintf(out, "\tlsr %s, r6, r11\n", gp_name(d_old));
                fprintf(out, "\t%s %s, %s\n", uxt, gp_name(d_old), gp_name(d_old));
                fprintf(out, "\tcmp %s, %s\n", gp_name(d_old), gp_name(exp));
                fprintf(out, "\tbne %scas_fail_%u\n", lp, seq);
                fprintf(out, "\t%s r12, %s\n", uxt, gp_name(des));
                fprintf(out, "\tbic r6, r6, r5\n");
                fprintf(out, "\torr r6, r6, r12, lsl r11\n");
                fprintf(out, "\tstrex r12, r6, [r10]\n");
                fprintf(out, "\tcmp r12, #0\n");
                fprintf(out, "\tbne %scas_lp_%u\n", lp, seq);
                fprintf(out, "\tmov %s, #1\n", gp_name(d_ok));
                fprintf(out, "\tb %scas_done_%u\n", lp, seq);
                fprintf(out, "%scas_fail_%u:\n", lp, seq);
                fprintf(out, "\tmov %s, #0\n", gp_name(d_ok));
                fprintf(out, "%scas_done_%u:\n", lp, seq);
                fprintf(out, "\tpop {r5, r6}\n");
                emit_dmb(ctx);
                return;
            }
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            emit_dmb(ctx);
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
            if (pir_arm_has_ldrex_subword(target)) {
                fprintf(out, "\tclrex\n");
            }
            fprintf(out, "\tmov %s, #0\n", gp_name(d_ok));
            fprintf(out, "%scas_done_%u:\n", lp, seq);
            emit_dmb(ctx);
            return;
        }

        case MI_T2_B:
            fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            maybe_flush_ltorg(ctx, true, false);
            return;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            arm32_emit_cond_cmp(ctx, ins, &cc);
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MCond cc = MCOND_EQ;
            arm32_emit_cond_cmp(ctx, ins, &cc);
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[1].u.block_id));
            return;
        }

        case MI_T2_CALL:
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_T2_CALL_IND: {
            MPReg rm = ins->ops[0].u.preg;
            if (pir_arm_has_blx(target)) {
                fprintf(out, "\tblx %s\n", gp_name(rm));
            } else if (rm == T2_LR) {
                fprintf(out, "\tmov r12, lr\n\tmov lr, pc\n\tbx r12\n");
            } else {
                fprintf(out, "\tmov lr, pc\n\tbx %s\n", gp_name(rm));
            }
            return;
        }

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg tbl = pick_tmp(idx, idx);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (ctx->lit_count > 0u && ctx->lit_est_bytes + jt->num_entries * 4u >= 2000u) {
                maybe_flush_ltorg(ctx, false, true);
            }
            if (arm32_is_imm12(jt->num_entries)) {
                fprintf(out, "\tcmp %s, #%u\n", gp_name(idx), jt->num_entries);
            } else {
                emit_li32(ctx, tbl, jt->num_entries);
                fprintf(out, "\tcmp %s, %s\n", gp_name(idx), gp_name(tbl));
            }
            fprintf(out, "\tbhs %sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "\tadr %s, %sF%u_JT%u\n", gp_name(tbl), lp, mf->fn_index, jtid);
            fprintf(out, "\tldr pc, [%s, %s, lsl #2]\n", gp_name(tbl), gp_name(idx));
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            if (ctx->lit_count > 0u) {
                ctx->lit_est_bytes += jt->num_entries * 4u + 16u;
                maybe_flush_ltorg(ctx, true, false);
            }
            return;
        }

        case MI_T2_RET:
            fprintf(out, "\tbx lr\n");
            maybe_flush_ltorg(ctx, true, false);
            return;

        case MI_T2_TRAP:
            fprintf(out, "\tudf #0\n");
            maybe_flush_ltorg(ctx, true, false);
            return;

        default:
            pir_asm_unexpected_op("arm32", ins->op);
    }
}

/* =========================================================================
 * ARM32 Liveness, Local Load-Use Scheduler & Peephole Optimizations
 * ========================================================================= */

static bool arm32_try_emit_pred_alu_select(Arm32AsmCtx *ctx, const MInst *alu, const MInst *sel,
                                           uint64_t live_after_sel) {
    FILE *out = ctx->base.out;
    if (sel->op != MI_T2_CMP_SELECT || sel->op_count < 5u) return false;
    if (sel->ops[3].kind != MOP_PREG || sel->ops[4].kind != MOP_PREG) return false;
    MPReg dr  = sel->ops[0].u.preg;
    MPReg lhs = sel->ops[1].u.preg;
    MPReg tr  = sel->ops[3].u.preg;
    MPReg fr  = sel->ops[4].u.preg;
    if (dr >= 16u || dr == T2_SP || dr == T2_PC) return false;
    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[1].kind != MOP_PREG) return false;

    MPReg tmp = alu->ops[0].u.preg;
    if (tmp >= 16u || tmp == T2_SP || tmp == T2_PC || tmp == dr || tmp == lhs) return false;
    if (sel->ops[2].kind == MOP_PREG) {
        if (tmp == sel->ops[2].u.preg) return false;
    } else if (sel->ops[2].kind == MOP_IMM) {
        uint32_t cv = (uint32_t)sel->ops[2].u.imm;
        if (sel->aux_id2 == 1u) {
            if (!arm32_is_imm12(cv)) return false;
        } else if (!arm32_is_imm12(cv) && !(cv != 0u && arm32_is_imm12(0u - cv))) {
            return false;
        }
    } else {
        return false;
    }
    if ((live_after_sel & (UINT64_C(1) << tmp)) != 0u) return false;

    MCond cc = (MCond)sel->aux_id;
    MCond eff_cc;
    if (dr == fr && tr == tmp) {
        eff_cc = cc;
    } else if (dr == tr && fr == tmp) {
        eff_cc = pir_asm_invert_cond(cc);
    } else {
        return false;
    }

    MPReg s1 = alu->ops[1].u.preg;
    if (s1 >= 16u || s1 == T2_SP || s1 == T2_PC) return false;
    const char *cs = pir_asm_arm32_cond_str(eff_cc);

    char rhs_buf[48];
    const char *mn = NULL;
    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->aux_id == 6u || alu->ops[2].kind != MOP_PREG) return false;
            MPReg s2 = alu->ops[2].u.preg;
            if (s2 >= 16u || s2 == T2_SP || s2 == T2_PC) return false;
            if (alu->op == MI_T2_SUB && alu->aux_id == 7u && alu->aux_width > 0u) {
                mn = "rsb";
                snprintf(rhs_buf, sizeof(rhs_buf), "%s, lsl #%u", gp_name(s2), (unsigned)alu->aux_width);
            } else {
                mn = (alu->op == MI_T2_AND && alu->aux_lane2 == 1u) ? "bic"
                   : (alu->op == MI_T2_ADD) ? "add" : (alu->op == MI_T2_SUB) ? "sub"
                   : (alu->op == MI_T2_AND) ? "and" : (alu->op == MI_T2_OR)  ? "orr" : "eor";
                const char *sh = arm32_shift_name(alu->aux_id);
                if (sh != NULL && alu->aux_width > 0u) {
                    snprintf(rhs_buf, sizeof(rhs_buf), "%s, %s #%u", gp_name(s2), sh, (unsigned)alu->aux_width);
                } else {
                    snprintf(rhs_buf, sizeof(rhs_buf), "%s", gp_name(s2));
                }
            }
            break;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            if (!arm32_is_imm12(imm)) return false;
            mn = (alu->op == MI_T2_ANDI) ? "and" : (alu->op == MI_T2_ORI) ? "orr" : "eor";
            snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)imm);
            break;
        }
        case MI_T2_ADDI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            if (!arm32_is_imm12(mag)) return false;
            mn = (s32 > 0) ? "add" : "sub";
            snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)mag);
            break;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            mn = (alu->op == MI_T2_LSRI && alu->aux_id == 1u) ? "ror"
               : (alu->op == MI_T2_SHLI) ? "lsl"
               : (alu->op == MI_T2_LSRI) ? "lsr" : "asr";
            snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)sh);
            break;
        }
        default:
            return false;
    }

    if (sel->aux_id2 == 1u) {
        if (sel->ops[2].kind == MOP_IMM) {
            fprintf(out, "\ttst %s, #%u\n", gp_name(lhs), (unsigned)(uint32_t)sel->ops[2].u.imm);
        } else {
            fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(sel->ops[2].u.preg));
        }
    } else if (sel->ops[2].kind == MOP_IMM) {
        emit_cmp_imm32(ctx, lhs, (uint32_t)sel->ops[2].u.imm);
    } else {
        fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(sel->ops[2].u.preg));
    }
    fprintf(out, "\t%s%s %s, %s, %s\n", mn, cs, gp_name(dr), gp_name(s1), rhs_buf);
    return true;
}

/* Check if `alu` can be emitted with the `s` flag-setting suffix to elide a following `cmp r, #0`. */
static bool arm32_try_emit_flag_setting_alu(FILE *out, const MInst *alu, MPReg want_r, bool need_signed) {
    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[0].u.preg != want_r) return false;
    if (want_r >= 16u || want_r == T2_SP || want_r == T2_PC) return false;

    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB: {
            if (need_signed) return false; /* V flag could be set on overflow */
            if (alu->aux_id == 6u || alu->ops[2].kind != MOP_PREG) return false;
            if (alu->op == MI_T2_SUB && alu->aux_id == 7u && alu->aux_width > 0u) {
                fprintf(out, "\trsbs %s, %s, %s, lsl #%u\n",
                        gp_name(want_r), gp_name(alu->ops[1].u.preg),
                        gp_name(alu->ops[2].u.preg), (unsigned)alu->aux_width);
                return true;
            }
            const char *mn = (alu->op == MI_T2_ADD) ? "adds" : "subs";
            const char *sh = arm32_shift_name(alu->aux_id);
            if (sh != NULL && alu->aux_width > 0u) {
                fprintf(out, "\t%s %s, %s, %s, %s #%u\n", mn,
                        gp_name(want_r), gp_name(alu->ops[1].u.preg),
                        gp_name(alu->ops[2].u.preg), sh, (unsigned)alu->aux_width);
            } else {
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        gp_name(want_r), gp_name(alu->ops[1].u.preg), gp_name(alu->ops[2].u.preg));
            }
            return true;
        }
        case MI_T2_ADDI: {
            if (need_signed || alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            if (!arm32_is_imm12(mag)) return false;
            fprintf(out, "\t%s %s, %s, #%u\n", (s32 > 0) ? "adds" : "subs",
                    gp_name(want_r), gp_name(alu->ops[1].u.preg), (unsigned)mag);
            return true;
        }
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->ops[2].kind != MOP_PREG) return false;
            const char *mn = (alu->op == MI_T2_AND && alu->aux_lane2 == 1u) ? "bics"
                           : (alu->op == MI_T2_AND) ? "ands"
                           : (alu->op == MI_T2_OR)  ? "orrs" : "eors";
            const char *sh = arm32_shift_name(alu->aux_id);
            if (sh != NULL && alu->aux_width > 0u) {
                fprintf(out, "\t%s %s, %s, %s, %s #%u\n", mn,
                        gp_name(want_r), gp_name(alu->ops[1].u.preg),
                        gp_name(alu->ops[2].u.preg), sh, (unsigned)alu->aux_width);
            } else {
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        gp_name(want_r), gp_name(alu->ops[1].u.preg), gp_name(alu->ops[2].u.preg));
            }
            return true;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            if (alu->op == MI_T2_ANDI && !arm32_is_imm12(imm) && arm32_is_imm12(~imm)) {
                fprintf(out, "\tbics %s, %s, #%u\n", gp_name(want_r), gp_name(alu->ops[1].u.preg), (unsigned)(~imm));
                return true;
            }
            if (!arm32_is_imm12(imm)) return false;
            const char *mn = (alu->op == MI_T2_ANDI) ? "ands"
                           : (alu->op == MI_T2_ORI)  ? "orrs" : "eors";
            fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(want_r), gp_name(alu->ops[1].u.preg), (unsigned)imm);
            return true;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            const char *mn = (alu->op == MI_T2_LSRI && alu->aux_id == 1u) ? "rors"
                           : (alu->op == MI_T2_SHLI) ? "lsls"
                           : (alu->op == MI_T2_LSRI) ? "lsrs" : "asrs";
            fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(want_r), gp_name(alu->ops[1].u.preg), sh);
            return true;
        }
        default:
            return false;
    }
}

static bool arm32_try_emit_phi_backedge(Arm32AsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                                        const MInst *insts, uint32_t ninst, uint32_t b,
                                        uint32_t next_live, const uint64_t *live_in,
                                        uint32_t j, uint32_t nxt, uint8_t *skip,
                                        PirDwarfLocState *loc_st,
                                        bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    const MInst *ins = &insts[j];
    uint32_t exit_blk = 0u;
    uint64_t clob_mask = 0u;
    if (is_elided_cmp) {
        exit_blk = redir_blk(ctx, elided_t_raw);
    } else {
        uint8_t tgt_idx = 0u;
        if (ins->op == MI_T2_FBC || !arm32_is_cond_br(ins->op, &tgt_idx) ||
            ins->op_count <= tgt_idx || ins->ops[tgt_idx].kind != MOP_BLOCK) {
            return false;
        }
        exit_blk  = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
        clob_mask = arm32_cond_cmp_clobber_mask(ins);
    }
    if (exit_blk <= b || exit_blk >= mf->blocks.len) return false;

    const MInst *copy_arr = insts;
    uint32_t copy_start = nxt;
    uint32_t copy_end_n = ninst;
    uint32_t edge_blk   = UINT32_MAX;
    bool consume_nxt_br = false;

    if (nxt == ninst) {
        if (next_live < mf->blocks.len && next_live > b && next_live != exit_blk &&
            (!ctx->blk_skip || !ctx->blk_skip[next_live]) &&
            mf->blocks.data[next_live].preds.len == 1u &&
            mf->blocks.data[next_live].preds.data[0] == b) {
            edge_blk = next_live;
        } else {
            return false;
        }
    } else if (insts[nxt].op == MI_T2_B && insts[nxt].op_count >= 1u &&
               insts[nxt].ops[0].kind == MOP_BLOCK) {
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt == ninst) {
            uint32_t cand = redir_blk(ctx, insts[nxt].ops[0].u.block_id);
            if (cand < mf->blocks.len && cand > b && cand != exit_blk &&
                (!ctx->blk_skip || !ctx->blk_skip[cand]) &&
                mf->blocks.data[cand].preds.len == 1u &&
                mf->blocks.data[cand].preds.data[0] == b) {
                edge_blk = cand;
                consume_nxt_br = true;
            }
        }
    }

    if (edge_blk != UINT32_MAX) {
        copy_arr   = mf->blocks.data[edge_blk].insts.data;
        copy_start = 0u;
        copy_end_n = mf->blocks.data[edge_blk].insts.len;
    }

    uint32_t ncopy = 0u;
    uint64_t dst_mask = 0u, use_mask = 0u;
    uint32_t p = copy_start;
    while (p < copy_end_n) {
        if ((edge_blk == UINT32_MAX && skip[p]) || copy_arr[p].op == MI_NOP) {
            p++;
            continue;
        }
        const MInst *ci = &copy_arr[p];
        bool is_gp_cp = (ci->op == MI_T2_MOV && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG &&
                         ci->ops[0].u.preg < 16u && ci->ops[0].u.preg != T2_SP &&
                         ci->ops[0].u.preg != T2_PC);
        bool is_fp_cp = (ci->op == MI_T2_VMOV_F && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG);
        if (!is_gp_cp && !is_fp_cp) break;
        MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
        if (d != s) {
            if (ncopy >= 4u) return false;
            bool wfp = (is_fp_cp && ci->width == 8u);
            dst_mask |= arm32_preg_bit(d, wfp);
            use_mask |= arm32_preg_bit(s, wfp);
            ncopy++;
        }
        p++;
    }
    if (ncopy == 0u || p >= copy_end_n) return false;
    const MInst *tail_b = &copy_arr[p];
    if (tail_b->op != MI_T2_B || tail_b->op_count < 1u || tail_b->ops[0].kind != MOP_BLOCK) return false;
    uint32_t after_b = p + 1u;
    while (after_b < copy_end_n &&
           (edge_blk == UINT32_MAX ? skip[after_b] != 0u : copy_arr[after_b].op == MI_NOP)) {
        after_b++;
    }
    if (after_b != copy_end_n) return false;

    uint32_t loop_blk = redir_blk(ctx, tail_b->ops[0].u.block_id);
    if (loop_blk > b) return false;
    if ((dst_mask & live_in[exit_blk]) != 0u) return false;
    if ((clob_mask & use_mask) != 0u) return false;

    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    MCond cc = elided_cc;
    if (!is_elided_cmp) {
        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, loc_st, ins->loc_idx);
        arm32_emit_cond_cmp(ctx, ins, &cc);
    }
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_arr[q].op == MI_NOP) continue;
        emit_inst(ctx, mf, &copy_arr[q]);
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    fprintf(out, "\tb%s %sF%u_B%u\n",
            pir_asm_arm32_cond_str(pir_asm_invert_cond(cc)), lp, mf->fn_index, loop_blk);

    uint32_t fall_blk = next_live;
    if (edge_blk != UINT32_MAX) {
        if (ctx->blk_skip) ctx->blk_skip[edge_blk] = true;
        if (consume_nxt_br) skip[nxt] = 1u;
        if (edge_blk == next_live) {
            fall_blk = next_live + 1u;
            while (fall_blk < mf->blocks.len && ctx->blk_skip && ctx->blk_skip[fall_blk]) {
                fall_blk++;
            }
        }
    } else {
        skip[p] = 1u;
    }
    if (exit_blk != fall_blk) {
        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, exit_blk);
    }
    return true;
}

static bool arm32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Arm32AsmCtx *ctx = (Arm32AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    ctx->blk_redir     = blk_redir;
    ctx->blk_skip      = blk_skip;
    ctx->lit_count     = 0u;
    ctx->lit_est_bytes = 0u;

    uint64_t ret_live = arm32_ret_live_mask(mf);
    uint64_t *live_in = arm32_compute_live_in(mf, ret_live);

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "%", pir_asm_arm32_needs_sym_quote);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        uint32_t ninst = blk->insts.len;
        MInst    inst_buf[256];
        uint8_t  skip_buf[256];
        uint64_t live_after_buf[256];
        MInst    *insts      = inst_buf;
        uint8_t  *skip       = skip_buf;
        uint64_t *live_after = live_after_buf;
        if (ninst > 256u) {
            insts      = (MInst *)malloc((size_t)ninst * sizeof(MInst));
            skip       = (uint8_t *)calloc((size_t)ninst, sizeof(uint8_t));
            live_after = (uint64_t *)malloc((size_t)ninst * sizeof(uint64_t));
            if (!insts || !skip || !live_after) abort();
        } else if (ninst > 0u) {
            memset(skip_buf, 0, (size_t)ninst);
        }
        if (ninst > 0u) {
            memcpy(insts, blk->insts.data, (size_t)ninst * sizeof(MInst));
        }

        /* Step 0: Local load-use pipeline hazard scheduling (Cortex-A5 / ARM926EJ-S). */
        arm32_schedule_load_use(insts, ninst);

        /* Compute exact live_after[j] on the scheduled block. */
        uint64_t live = 0u;
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            uint32_t sb = blk->succs.data[s];
            if (sb < nb) live |= live_in[sb];
        }
        for (uint32_t j = ninst; j-- > 0u; ) {
            const MInst *ins = &insts[j];
            if (ins->op == MI_T2_SWITCH_TBL && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_JTABLE) {
                const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
                if (jt->default_blk < nb) live |= live_in[jt->default_blk];
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    if (jt->targets[k] < nb) live |= live_in[jt->targets[k]];
                }
            }
            live_after[j] = live;
            live = arm32_live_step_inst(ins, live, ret_live);
        }

        for (uint32_t j = 0u; j < ninst; ++j) {
            if (skip[j]) continue;
            if (ctx->lit_count > 0u) {
                maybe_flush_ltorg(ctx, false, false);
                ctx->lit_est_bytes += 16u;
            }
            const MInst *ins = &insts[j];

            /* 1. Dead pure instruction elimination (skip only if ALL defined regs are dead). */
            if (arm32_is_pure_def_op(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                bool wfp = (ins->width == 8u);
                bool all_dead = true;
                for (uint8_t dk = 0u; dk < ins->op_count; ++dk) {
                    if (ins->ops[dk].kind == MOP_PREG && ins->ops[dk].is_def) {
                        MPReg dr = ins->ops[dk].u.preg;
                        if (dr == T2_SP || dr == T2_PC ||
                            (live_after[j] & arm32_preg_bit(dr, wfp)) != 0u) {
                            all_dead = false;
                            break;
                        }
                    }
                }
                if (all_dead) continue;
            }

            /* 2. Fallthrough elimination for final unconditional branch. */
            if (ins->op == MI_T2_B && j + 1u == ninst) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_live) continue;
            }

            /* 3. Post-increment `rle_decode` peephole:
             *    uxth r, s; add r, r, #1; mov s2, r; sub r, r, #1; uxth r, r
             *    ==> uxth r, s; add s2, r, #1 */
            if (pir_arm_has_sxt_uxt(target) && j + 4u < ninst &&
                ins->op == MI_T2_EXT && !ins->is_signed && ins->width == 2u &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u] && !skip[j + 4u]) {
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                const MInst *i4 = &insts[j + 4u];
                MPReg r = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (i1->op == MI_T2_ADDI && i1->aux_id == 0u && i1->ops[0].u.preg == r && i1->ops[1].u.preg == r && i1->ops[2].u.imm == 1 &&
                    i2->op == MI_T2_MOV  && i2->ops[1].u.preg == r && i2->ops[0].u.preg != r &&
                    i3->op == MI_T2_ADDI && i3->aux_id == 0u && i3->ops[0].u.preg == r && i3->ops[1].u.preg == r && i3->ops[2].u.imm == -1 &&
                    i4->op == MI_T2_EXT  && !i4->is_signed && i4->width == 2u &&
                    i4->ops[0].u.preg == r && i4->ops[1].u.preg == r) {
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fprintf(out, "\tuxth %s, %s\n", gp_name(r), gp_name(s));
                    fprintf(out, "\tadd %s, %s, #1\n", gp_name(i2->ops[0].u.preg), gp_name(r));
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = skip[j + 4u] = 1u;
                    continue;
                }
            }
            /* 3b. 4-insn post-inc `rle_decode` peephole (when leading uxth was already elided):
             *    add r, s, #1; mov s2, r; sub r, r, #1; uxth r, r  (r != s, s2 != r)
             *    ==> uxth r, s; add s2, s, #1 (bit-for-bit identical!) */
            if (pir_arm_has_sxt_uxt(target) && j + 3u < ninst &&
                ins->op == MI_T2_ADDI && ins->aux_id == 0u && ins->ops[2].u.imm == 1 &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                MPReg r = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (r != s &&
                    i1->op == MI_T2_MOV  && i1->ops[1].u.preg == r && i1->ops[0].u.preg != r &&
                    i2->op == MI_T2_ADDI && i2->aux_id == 0u && i2->ops[0].u.preg == r &&
                    i2->ops[1].u.preg == r && i2->ops[2].u.imm == -1 &&
                    i3->op == MI_T2_EXT  && !i3->is_signed && i3->width == 2u &&
                    i3->ops[0].u.preg == r && i3->ops[1].u.preg == r) {
                    MPReg s2 = i1->ops[0].u.preg;
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fprintf(out, "\tuxth %s, %s\n", gp_name(r), gp_name(s));
                    fprintf(out, "\tadd %s, %s, #1\n", gp_name(s2), gp_name(s));
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                    continue;
                }
            }

            /* 4. AES xtime / bit-test immediate select:
             *    ANDI d, src, #mask; LI r1, imm1; LI r2, imm2; [CMP_]SELECT d, d, [#0], tv, fv
             *    ==> tst src, #mask; movne d, #tv; moveq d, #fv  (3 cycles instead of 6!) */
            if (j + 3u < ninst && ins->op == MI_T2_ANDI &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                uint32_t mask = (uint32_t)ins->ops[2].u.imm;
                MPReg d = ins->ops[0].u.preg, src = ins->ops[1].u.preg;
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                if (arm32_is_imm12(mask) && i1->op == MI_T2_LI && i2->op == MI_T2_LI) {
                    bool ok_sel = false;
                    MPReg tv = MREG_NONE, fv = MREG_NONE;
                    if (i3->op == MI_T2_SELECT && i3->ops[0].u.preg == d && i3->ops[1].u.preg == d) {
                        ok_sel = true; tv = i3->ops[2].u.preg; fv = i3->ops[3].u.preg;
                    } else if (i3->op == MI_T2_CMP_SELECT && i3->aux_id2 == 0u &&
                               i3->ops[3].kind == MOP_PREG && i3->ops[4].kind == MOP_PREG &&
                               i3->ops[0].u.preg == d &&
                               i3->ops[1].u.preg == d && i3->ops[2].kind == MOP_IMM &&
                               i3->ops[2].u.imm == 0 &&
                               ((MCond)i3->aux_id == MCOND_NE || (MCond)i3->aux_id == MCOND_EQ)) {
                        ok_sel = true;
                        if ((MCond)i3->aux_id == MCOND_NE) { tv = i3->ops[3].u.preg; fv = i3->ops[4].u.preg; }
                        else                               { tv = i3->ops[4].u.preg; fv = i3->ops[3].u.preg; }
                    }
                    if (ok_sel) {
                        MPReg r1 = i1->ops[0].u.preg, r2 = i2->ops[0].u.preg;
                        if (r1 != r2 && r1 != d && r2 != d &&
                            ((tv == r1 && fv == r2) || (tv == r2 && fv == r1)) &&
                            (live_after[j + 3u] & ((UINT64_C(1) << r1) | (UINT64_C(1) << r2))) == 0u) {
                            uint32_t tv_imm = (tv == r1) ? (uint32_t)i1->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                            uint32_t fv_imm = (fv == r1) ? (uint32_t)i1->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                            if (arm32_is_imm12(tv_imm) && arm32_is_imm12(fv_imm)) {
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                fprintf(out, "\ttst %s, #%u\n", gp_name(src), (unsigned)mask);
                                fprintf(out, "\tmovne %s, #%u\n", gp_name(d), (unsigned)tv_imm);
                                fprintf(out, "\tmoveq %s, #%u\n", gp_name(d), (unsigned)fv_imm);
                                skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                                continue;
                            }
                        }
                    }
                }
            }

            /* 5. Post-increment load/store folding (`ldr/str rt, [rn], #imm` or `[rn], rm`). */
            if ((ins->op == MI_T2_LD || ins->op == MI_T2_ST) &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                MPReg rt = ins->ops[0].u.preg, rn = ins->ops[1].u.preg;
                bool is_ld = (ins->op == MI_T2_LD);
                if (rn != T2_SP && rn != T2_PC && rn != T2_R12 && rn != T2_R11 && rn != T2_R10 && rt != rn) {
                    int64_t lim = (ins->width == 2u || (is_ld && ins->width == 1u && ins->is_signed)) ? 255 : 4095;
                    for (uint32_t k = j + 1u; k < ninst && k <= j + 6u; ++k) {
                        if (skip[k]) continue;
                        const MInst *cand = &insts[k];
                        if (cand->op == MI_T2_ADDI && cand->aux_id == 0u &&
                            cand->ops[0].u.preg == rn && cand->ops[1].u.preg == rn &&
                            cand->ops[2].kind == MOP_IMM &&
                            cand->ops[2].u.imm >= -lim && cand->ops[2].u.imm <= lim &&
                            cand->ops[2].u.imm != 0) {
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            fprintf(out, "\t%s %s, [%s], #%" PRId64 "\n",
                                    is_ld ? arm32_ld_mn(ins) : arm32_st_mn(ins),
                                    gp_name(rt), gp_name(rn), cand->ops[2].u.imm);
                            skip[k] = 1u;
                            goto next_inst;
                        }
                        if (cand->op == MI_T2_ADD && cand->aux_id == 0u &&
                            cand->ops[0].u.preg == rn &&
                            (cand->ops[1].u.preg == rn || cand->ops[2].u.preg == rn)) {
                            MPReg rm = (cand->ops[1].u.preg == rn) ? cand->ops[2].u.preg : cand->ops[1].u.preg;
                            if (rm != rn && rm != T2_SP && rm != T2_PC && (!is_ld || rm != rt)) {
                                /* Ensure rm is not modified between j and k. */
                                bool rm_mod = false;
                                for (uint32_t m = j + 1u; m < k; ++m) {
                                    if (skip[m]) continue;
                                    for (uint8_t opi = 0u; opi < insts[m].op_count; ++opi) {
                                        if (insts[m].ops[opi].kind == MOP_PREG &&
                                            insts[m].ops[opi].is_def && insts[m].ops[opi].u.preg == rm) {
                                            rm_mod = true; break;
                                        }
                                    }
                                    if (rm_mod) break;
                                }
                                if (!rm_mod) {
                                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                    fprintf(out, "\t%s %s, [%s], %s\n",
                                            is_ld ? arm32_ld_mn(ins) : arm32_st_mn(ins),
                                            gp_name(rt), gp_name(rn), gp_name(rm));
                                    skip[k] = 1u;
                                    goto next_inst;
                                }
                            }
                        }
                        if (arm32_inst_stops_postinc_scan(cand, rn)) break;
                    }
                }
            }

            /* 5b. Adjacent 8-byte-aligned even-register pair -> ARMv5TE+ LDRD / STRD. */
            if (j + 1u < ninst && !skip[j + 1u] &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST)) {
                bool is_ld = false;
                MPReg rt = 0u, rn = 0u;
                int64_t off = 0;
                if (arm32_match_ldrd_strd(ctx->base.target, ins, &insts[j + 1u],
                                          &is_ld, &rt, &rn, &off)) {
                    MPReg rt2 = T2_GP(t2_reg_num(rt) + 1u);
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    if (off == 0) {
                        fprintf(out, "\t%s %s, %s, [%s]\n",
                                is_ld ? "ldrd" : "strd", gp_name(rt), gp_name(rt2), gp_name(rn));
                    } else {
                        fprintf(out, "\t%s %s, %s, [%s, #%" PRId64 "]\n",
                                is_ld ? "ldrd" : "strd", gp_name(rt), gp_name(rt2), gp_name(rn), off);
                    }
                    skip[j + 1u] = 1u;
                    goto next_inst;
                }
            }

            /* 6. Zero-overhead ARM32 predicated ALU over MI_T2_CMP_SELECT (`crc16_ccitt`, etc.). */
            if (j + 1u < ninst && !skip[j + 1u] && insts[j + 1u].op == MI_T2_CMP_SELECT) {
                if (arm32_try_emit_pred_alu_select(ctx, ins, &insts[j + 1u], live_after[j + 1u])) {
                    skip[j + 1u] = 1u;
                    continue;
                }
            }

            /* 7. Coalesce consecutive MI_T2_CMP_SELECT sharing identical compare (`bsearch_i16`!). */
            if (ins->op == MI_T2_CMP_SELECT && j + 1u < ninst && !skip[j + 1u] &&
                ins->aux_id2 == insts[j + 1u].aux_id2 &&
                ins->ops[3].kind == MOP_PREG && ins->ops[4].kind == MOP_PREG &&
                insts[j + 1u].ops[3].kind == MOP_PREG && insts[j + 1u].ops[4].kind == MOP_PREG &&
                arm32_cmp_select_same_cmp(ins, &insts[j + 1u])) {
                const MInst *sel2 = &insts[j + 1u];
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                if (ins->aux_id2 == 1u) {
                    if (ins->ops[2].kind == MOP_IMM) {
                        uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                        if (arm32_is_imm12(imm)) {
                            fprintf(out, "\ttst %s, #%u\n", gp_name(ins->ops[1].u.preg), (unsigned)imm);
                        } else {
                            MPReg tmp = pick_tmp(ins->ops[1].u.preg, ins->ops[1].u.preg);
                            emit_li32(ctx, tmp, imm);
                            fprintf(out, "\ttst %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(tmp));
                        }
                    } else {
                        fprintf(out, "\ttst %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
                    }
                } else if (ins->ops[2].kind == MOP_IMM) {
                    emit_cmp_imm32(ctx, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
                } else {
                    fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
                }
                for (int si = 0; si < 2; ++si) {
                    const MInst *s = (si == 0) ? ins : sel2;
                    MPReg dr = s->ops[0].u.preg, tr = s->ops[3].u.preg, fr = s->ops[4].u.preg;
                    MCond cc = (MCond)s->aux_id;
                    MCond inv = pir_asm_invert_cond(cc);
                    if (dr != tr) fprintf(out, "\tmov%s %s, %s\n", pir_asm_arm32_cond_str(cc), gp_name(dr), gp_name(tr));
                    if (dr != fr) fprintf(out, "\tmov%s %s, %s\n", pir_asm_arm32_cond_str(inv), gp_name(dr), gp_name(fr));
                }
                skip[j + 1u] = 1u;
                continue;
            }

            /* 7b. Hoist flag-setting countdown (`subs cnt, cnt, #1`) BEFORE an independent
             *     non-flag-setting ALU (`mla`/`mul`/`add`/...) to eliminate the 1-cycle
             *     Cortex-A5/ARM926 load-use stall on the preceding load (`sum_i16`/`dot_q15`/`matmul_i16`!). */
            if (j + 2u < ninst && !skip[j + 1u] && !skip[j + 2u] &&
                !arm32_inst_clobbers_flags(ins) &&
                (ins->op == MI_T2_MLA || ins->op == MI_T2_MLS || ins->op == MI_T2_MUL ||
                 ins->op == MI_T2_ADD || ins->op == MI_T2_SUB || ins->op == MI_T2_AND ||
                 ins->op == MI_T2_OR  || ins->op == MI_T2_XOR)) {
                const MInst *alu2 = &insts[j + 1u];
                const MInst *br   = &insts[j + 2u];
                bool is_z_br = (br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ);
                bool is_bci0 = (br->op == MI_T2_BCI && br->ops[1].kind == MOP_IMM &&
                                br->ops[1].u.imm == 0 &&
                                (br->ops[2].u.cond == MCOND_EQ || br->ops[2].u.cond == MCOND_NE ||
                                 br->ops[2].u.cond == MCOND_LT || br->ops[2].u.cond == MCOND_GE));
                if (is_z_br || is_bci0) {
                    uint64_t d1 = 0u, u1 = 0u, d2 = 0u, u2 = 0u;
                    bool l1 = false, s1 = false, b1 = false, l2 = false, s2 = false, b2 = false;
                    if (arm32_sched_inst_masks(ins, &d1, &u1, &l1, &s1, &b1) && !b1 &&
                        arm32_sched_inst_masks(alu2, &d2, &u2, &l2, &s2, &b2) && !b2 &&
                        ((d1 & (u2 | d2)) == 0u) && ((u1 & d2) == 0u)) {
                        MPReg want_r = br->ops[0].u.preg;
                        MCond cc = is_z_br ? ((br->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ) : br->ops[2].u.cond;
                        bool need_signed = (cc == MCOND_LT || cc == MCOND_GE);
                        uint32_t t_raw = is_z_br ? br->ops[1].u.block_id : br->ops[3].u.block_id;
                        if (arm32_try_emit_flag_setting_alu(out, alu2, want_r, need_signed)) {
                            /* ins does NOT modify CPSR flags, so flags from alu2 remain intact! */
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            emit_inst(ctx, mf, ins);
                            MCond eff_cc = (cc == MCOND_LT) ? MCOND_MI : (cc == MCOND_GE) ? MCOND_PL : cc;
                            uint32_t after_br = j + 3u;
                            while (after_br < ninst && skip[after_br]) after_br++;
                            if (arm32_try_emit_phi_backedge(ctx, mod, mf, insts, ninst, b, next_live, live_in,
                                                            j + 2u, after_br, skip, &loc_st, true, eff_cc, t_raw)) {
                                skip[j + 1u] = skip[j + 2u] = 1u;
                                continue;
                            }
                            if (after_br < ninst && insts[after_br].op == MI_T2_B && after_br + 1u == ninst) {
                                uint32_t t_true  = redir_blk(ctx, t_raw);
                                uint32_t t_false = redir_blk(ctx, insts[after_br].ops[0].u.block_id);
                                if (t_true == next_live || (t_false <= b && (t_true > b || t_false == b))) {
                                    fprintf(out, "\tb%s %sF%u_B%u\n",
                                            pir_asm_arm32_cond_str(pir_asm_invert_cond(eff_cc)), lp, mf->fn_index, t_false);
                                    if (t_true != next_live) {
                                        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, t_true);
                                    }
                                    skip[j + 1u] = skip[j + 2u] = skip[after_br] = 1u;
                                    continue;
                                }
                            }
                            fprintf(out, "\tb%s %sF%u_B%u\n",
                                    pir_asm_arm32_cond_str(eff_cc), lp, mf->fn_index, redir_blk(ctx, t_raw));
                            skip[j + 1u] = skip[j + 2u] = 1u;
                            continue;
                        }
                    }
                }
            }

            /* 8. Flag-setting ALU + `cmp r, #0` elision! */
            if (j + 1u < ninst && !skip[j + 1u]) {
                const MInst *br = &insts[j + 1u];
                bool is_z_br = (br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ);
                bool is_bci0 = (br->op == MI_T2_BCI && br->ops[1].kind == MOP_IMM &&
                                br->ops[1].u.imm == 0 &&
                                (br->ops[2].u.cond == MCOND_EQ || br->ops[2].u.cond == MCOND_NE ||
                                 br->ops[2].u.cond == MCOND_LT || br->ops[2].u.cond == MCOND_GE));
                if (is_z_br || is_bci0) {
                    MPReg want_r = br->ops[0].u.preg;
                    MCond cc = is_z_br ? ((br->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ) : br->ops[2].u.cond;
                    bool need_signed = (cc == MCOND_LT || cc == MCOND_GE);
                    uint32_t t_raw = is_z_br ? br->ops[1].u.block_id : br->ops[3].u.block_id;
                    if (arm32_try_emit_flag_setting_alu(out, ins, want_r, need_signed)) {
                        MCond eff_cc = (cc == MCOND_LT) ? MCOND_MI : (cc == MCOND_GE) ? MCOND_PL : cc;
                        uint32_t after_br = j + 2u;
                        while (after_br < ninst && skip[after_br]) after_br++;
                        if (arm32_try_emit_phi_backedge(ctx, mod, mf, insts, ninst, b, next_live, live_in,
                                                        j + 1u, after_br, skip, &loc_st, true, eff_cc, t_raw)) {
                            skip[j + 1u] = 1u;
                            continue;
                        }
                        if (after_br < ninst && insts[after_br].op == MI_T2_B && after_br + 1u == ninst) {
                            uint32_t t_true  = redir_blk(ctx, t_raw);
                            uint32_t t_false = redir_blk(ctx, insts[after_br].ops[0].u.block_id);
                            if (t_true == next_live || (t_false <= b && t_true > b)) {
                                fprintf(out, "\tb%s %sF%u_B%u\n",
                                        pir_asm_arm32_cond_str(pir_asm_invert_cond(eff_cc)), lp, mf->fn_index, t_false);
                                if (t_true != next_live) {
                                    fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, t_true);
                                }
                                skip[j + 1u] = skip[after_br] = 1u;
                                continue;
                            }
                        }
                        fprintf(out, "\tb%s %sF%u_B%u\n",
                                pir_asm_arm32_cond_str(eff_cc), lp, mf->fn_index, redir_blk(ctx, t_raw));
                        skip[j + 1u] = 1u;
                        continue;
                    }
                }
            }

            /* 9. Conditional branch optimizations: phi-copy backedge & branch inversion! */
            uint8_t br_tgt_idx = 0u;
            if (arm32_is_cond_br(ins->op, &br_tgt_idx)) {
                uint32_t nxt_idx = j + 1u;
                while (nxt_idx < ninst && skip[nxt_idx]) nxt_idx++;

                if (arm32_try_emit_phi_backedge(ctx, mod, mf, insts, ninst, b, next_live, live_in,
                                                j, nxt_idx, skip, &loc_st, false, MCOND_EQ, 0u)) {
                    continue;
                }

                if (nxt_idx < ninst && insts[nxt_idx].op == MI_T2_B) {
                    uint32_t after_b = nxt_idx + 1u;
                    while (after_b < ninst && skip[after_b]) after_b++;
                    if (after_b == ninst) {
                        uint32_t t_true  = redir_blk(ctx, ins->ops[br_tgt_idx].u.block_id);
                        uint32_t t_false = redir_blk(ctx, insts[nxt_idx].ops[0].u.block_id);
                        if (t_true == next_live || (t_false <= b && t_true > b)) {
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            MCond cc = MCOND_EQ;
                            arm32_emit_cond_cmp(ctx, ins, &cc);
                            fprintf(out, "\tb%s %sF%u_B%u\n",
                                    pir_asm_arm32_cond_str(pir_asm_invert_cond(cc)), lp, mf->fn_index, t_false);
                            if (t_true != next_live) {
                                fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, t_true);
                            }
                            skip[nxt_idx] = 1u;
                            continue;
                        }
                    }
                }
            }

            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
        next_inst:;
        }

        if (insts != inst_buf) free(insts);
        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
    }

    maybe_flush_ltorg(ctx, true, true);

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir = NULL;
    ctx->blk_skip  = NULL;
    free(blk_redir);
    free(blk_skip);
    free(live_in);
    return true;
}

void pir_arm32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Arm32AsmCtx *ctx = (Arm32AsmCtx *)calloc(1u, sizeof(Arm32AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, arm32_emit_function);
    PirArmIsa isa = pir_arm_effective_isa(target);
    if (isa == PIR_ARM_ISA_V4T) {
        ctx->base.header_prefix = "@ Generated by pirc (ARM32 A32 ARMv4T soft-float)\n\t.syntax unified\n\t.arch armv4t\n\t.arm\n";
    } else if (isa == PIR_ARM_ISA_V5TE) {
        ctx->base.header_prefix = "@ Generated by pirc (ARM32 A32 ARMv5TE soft-float)\n\t.syntax unified\n\t.arch armv5te\n\t.arm\n";
    } else if (isa == PIR_ARM_ISA_V6) {
        ctx->base.header_prefix = target->caps.has_hw_fp
            ? "@ Generated by pirc (ARM32 A32 ARMv6 VFPv2)\n\t.syntax unified\n\t.arch armv6\n\t.fpu vfp\n\t.arm\n"
            : "@ Generated by pirc (ARM32 A32 ARMv6 soft-float)\n\t.syntax unified\n\t.arch armv6\n\t.arm\n";
    } else {
        ctx->base.header_prefix = target->caps.has_hw_fp
            ? "@ Generated by pirc (ARM32 A32 ARMv7-A VFPv3-D16)\n\t.syntax unified\n\t.arch armv7-a\n\t.arch_extension idiv\n\t.fpu vfpv3-d16\n\t.arm\n"
            : "@ Generated by pirc (ARM32 A32 ARMv7-A soft-float)\n\t.syntax unified\n\t.arch armv7-a\n\t.arch_extension idiv\n\t.arm\n";
    }
}

/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified MIPS32 (MIPS32r2 O32) & MIPS64 (MIPS64r2/MSA N64) Assembly Emitter (ELF).
 *
 * Emits strict `.set noreorder` / `.set noat` / `.set nomacro` assembly with
 * delay-slot filling, branch relaxation, CP1 IEEE-754 FPU, `ll`/`sc` (`lld`/`scd`)
 * + `sync` atomics, Linux LE TLS, and MIPS64 MSA SIMD (`MI_VEC_*`).
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "backend/mips64/mips64_common.h"

typedef struct {
    PirAsmBaseCtx   base;
    bool            is_64;
    uint32_t        local_seq;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirConstPool    f64_pool;
} MipsAsmCtx;

static uint32_t redir_blk(const MipsAsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static const char *MIPS_GP_NAMES[32] = {
    "$0",  "$1",  "$2",  "$3",  "$4",  "$5",  "$6",  "$7",
    "$8",  "$9",  "$10", "$11", "$12", "$13", "$14", "$15",
    "$16", "$17", "$18", "$19", "$20", "$21", "$22", "$23",
    "$24", "$25", "$26", "$27", "$28", "$sp", "$fp", "$ra"
};

static const char *MIPS_FP_NAMES[32] = {
    "$f0",  "$f1",  "$f2",  "$f3",  "$f4",  "$f5",  "$f6",  "$f7",
    "$f8",  "$f9",  "$f10", "$f11", "$f12", "$f13", "$f14", "$f15",
    "$f16", "$f17", "$f18", "$f19", "$f20", "$f21", "$f22", "$f23",
    "$f24", "$f25", "$f26", "$f27", "$f28", "$f29", "$f30", "$f31"
};

static const char *MIPS_MSA_NAMES[32] = {
    "$w0",  "$w1",  "$w2",  "$w3",  "$w4",  "$w5",  "$w6",  "$w7",
    "$w8",  "$w9",  "$w10", "$w11", "$w12", "$w13", "$w14", "$w15",
    "$w16", "$w17", "$w18", "$w19", "$w20", "$w21", "$w22", "$w23",
    "$w24", "$w25", "$w26", "$w27", "$w28", "$w29", "$w30", "$w31"
};

static const char *gp_name(MPReg p) {
    return MIPS_GP_NAMES[mips_reg_num(p) & 31u];
}

static const char *fp_name(MPReg p) {
    return MIPS_FP_NAMES[mips_reg_num(p) & 31u];
}

static const char *msa_name(MPReg p) {
    return MIPS_MSA_NAMES[mips_reg_num(p) & 31u];
}

static char msa_df_ch(uint32_t df) {
    static const char CH[4] = { 'b', 'h', 'w', 'd' };
    return CH[df & 3u];
}

static void emit_msa_be_swap(FILE *out, MVecArr arr, const char *wd, const char *ws) {
    switch (arr) {
        case MARR_2S: case MARR_4S: case MARR_8S: case MARR_16S:
            fprintf(out, "\tshf.w %s, %s, 0xb1\n", wd, ws);
            break;
        case MARR_4H: case MARR_8H: case MARR_16H: case MARR_32H:
            fprintf(out, "\tshf.h %s, %s, 0x1b\n", wd, ws);
            break;
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B:
            fprintf(out, "\tshf.b %s, %s, 0x1b\n", wd, ws);
            fprintf(out, "\tshf.w %s, %s, 0xb1\n", wd, wd);
            break;
        case MARR_2D: case MARR_4D: case MARR_8D: case MARR_NONE:
            if (strcmp(wd, ws) != 0) fprintf(out, "\tmove.v %s, %s\n", wd, ws);
            break;
    }
}

static void mips_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, pir_asm_mips_needs_sym_quote);
}

static uint32_t add_f64_const(MipsAsmCtx *ctx, uint64_t bits) {
    return pir_const_pool_add(&ctx->f64_pool, bits, 8u);
}

static void emit_li32(FILE *out, const char *rd, int64_t val) {
    uint32_t u = (uint32_t)val;
    int32_t  s = (int32_t)u;
    if (u == 0u) {
        fprintf(out, "\taddu %s, $0, $0\n", rd);
    } else if (s >= -32768 && s <= 32767) {
        fprintf(out, "\taddiu %s, $0, %d\n", rd, (int)s);
    } else if (u <= 0xFFFFu) {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)u);
    } else if ((u & 0xFFFFu) == 0u) {
        fprintf(out, "\tlui %s, %u\n", rd, (unsigned)(u >> 16u));
    } else {
        fprintf(out, "\tlui %s, %u\n", rd, (unsigned)(u >> 16u));
        fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)(u & 0xFFFFu));
    }
}

static void emit_li64(FILE *out, const char *rd, int64_t val) {
    uint64_t u = (uint64_t)val;
    if (val == 0) {
        fprintf(out, "\tdaddu %s, $0, $0\n", rd);
        return;
    }
    if (val >= -32768 && val <= 32767) {
        fprintf(out, "\tdaddiu %s, $0, %" PRId64 "\n", rd, val);
        return;
    }
    if (u <= 0xFFFFu) {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)u);
        return;
    }
    if (u <= 0x7FFFFFFFu) {
        fprintf(out, "\tlui %s, %u\n", rd, (unsigned)(u >> 16u));
        if ((u & 0xFFFFu) != 0u) {
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)(u & 0xFFFFu));
        }
        return;
    }
    if (u <= 0xFFFFFFFFULL) {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)(u >> 16u));
        fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
        if ((u & 0xFFFFu) != 0u) {
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)(u & 0xFFFFu));
        }
        return;
    }
    if ((u >> 31u) == UINT64_C(0x1FFFFFFFF)) {
        uint32_t hi16 = (uint32_t)((u >> 16u) & 0xFFFFu);
        uint32_t lo16 = (uint32_t)(u & 0xFFFFu);
        fprintf(out, "\tlui %s, %u\n", rd, (unsigned)hi16);
        if (lo16 != 0u) {
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)lo16);
        }
        return;
    }
    uint32_t c3 = (uint32_t)((u >> 48u) & 0xFFFFu);
    uint32_t c2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t c1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t c0 = (uint32_t)(u & 0xFFFFu);
    if (c3 != 0u) {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)c3);
        if (c2 == 0u && c1 == 0u && c0 == 0u) {
            fprintf(out, "\tdsll32 %s, %s, 16\n", rd, rd);
            return;
        }
        if (c2 == 0u && c1 == 0u) {
            fprintf(out, "\tdsll32 %s, %s, 16\n", rd, rd);
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c0);
            return;
        }
        if (c2 == 0u) {
            fprintf(out, "\tdsll32 %s, %s, 0\n", rd, rd);
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c1);
            fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
            if (c0 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c0);
            return;
        }
        fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
        fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c2);
    } else {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)c2);
    }
    if (c1 == 0u) {
        fprintf(out, "\tdsll32 %s, %s, 0\n", rd, rd);
        if (c0 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c0);
        return;
    }
    fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
    fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c1);
    fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
    if (c0 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c0);
}

static void emit_branch_cond(MipsAsmCtx *ctx, const MFunc *mf, MCond c,
                             MPReg r1, MPReg r2, uint32_t dst_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    const char *rs1 = gp_name(r1);
    const char *rs2 = gp_name(r2);
    if (r2 == MIPS_ZERO &&
        (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)) {
        const char *mn  = (c == MCOND_LT) ? "bltz" : (c == MCOND_GE) ? "bgez"
                        : (c == MCOND_GT) ? "bgtz" : "blez";
        const char *inv = (c == MCOND_LT) ? "bgez" : (c == MCOND_GE) ? "bltz"
                        : (c == MCOND_GT) ? "blez" : "bgtz";
        if (ctx->need_branch_relax) {
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\t%s %s, %sBRX%u\n\tnop\n", inv, rs1, lp, seq);
            fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, mf->fn_index, dst_blk);
            fprintf(out, "%sBRX%u:\n", lp, seq);
        } else {
            fprintf(out, "\t%s %s, %sBB%u_%u\n\tnop\n", mn, rs1, lp, mf->fn_index, dst_blk);
        }
        return;
    }
    pir_asm_mips_emit_bcc(out, ctx->base.target, mf->fn_index,
                          c, rs1, rs2, dst_blk, ctx->need_branch_relax, &ctx->local_seq);
}

static void emit_mips_bc1(MipsAsmCtx *ctx, const MFunc *mf, bool on_true, uint32_t dst_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (ctx->need_branch_relax) {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %sBRX%u\n\tnop\n", on_true ? "bc1f" : "bc1t", lp, seq);
        fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, mf->fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        fprintf(out, "\t%s %sBB%u_%u\n\tnop\n", on_true ? "bc1t" : "bc1f", lp, mf->fn_index, dst_blk);
    }
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    MipsAsmCtx *ctx = (MipsAsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    bool is_64 = ctx->is_64;
    const char *add_p  = is_64 ? "daddu"  : "addu";
    const char *addi_p = is_64 ? "daddiu" : "addiu";

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            if (is_64) emit_li64(out, gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            else       emit_li32(out, gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\t%s %s, %s, $0\n", add_p,
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s %s, $sp, $0\n", add_p, gp_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\t%s $sp, %s, $0\n", add_p, gp_name(ins->ops[0].u.preg));
            }
            return;

        case MI_RV32_SYM_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            fprintf(out, "\tlui %s, %%hi(", rd);
            mips_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            fprintf(out, "\t%s %s, %s, %%lo(", addi_p, rd, rd);
            mips_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            if (target->os == PIR_OS_BAREMETAL) {
                fprintf(out, "\tlui %s, %%hi(", rd);
                mips_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\t%s %s, %s, %%lo(", addi_p, rd, rd);
                mips_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
            } else {
                fprintf(out, "\t.set push\n\t.set %s\n\trdhwr $1, $29\n\t.set pop\n",
                        is_64 ? "mips64r2" : "mips32r2");
                fprintf(out, "\tlui %s, %%tprel_hi(", rd);
                mips_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\t%s %s, %s, %%tprel_lo(", addi_p, rd, rd);
                mips_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\t%s %s, %s, $1\n", add_p, rd, rd);
            }
            return;
        }

        case MI_RV32_LD: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lb" : "lbu")
                           : (ins->width == 2u) ? (ins->is_signed ? "lh" : "lhu")
                           : (is_64 && ins->width == 8u) ? "ld"
                           : (is_64 && !ins->is_signed)  ? "lwu" : "lw";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_ST: {
            const char *mn = (ins->width == 1u) ? "sb"
                           : (ins->width == 2u) ? "sh"
                           : (is_64 && ins->width == 8u) ? "sd" : "sw";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FLD:
            if (is_64 && ins->width == 16u) {
                fprintf(out, "\tld.d %s, %" PRId64 "(%s)\n",
                        msa_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "lwc1" : "ldc1",
                        fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_FST:
            if (is_64 && ins->width == 16u) {
                fprintf(out, "\tst.d %s, %" PRId64 "(%s)\n",
                        msa_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "swc1" : "sdc1",
                        fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_ADD:
            fprintf(out, "\t%s %s, %s, %s\n", (is_64 && ins->width != 4u) ? "daddu" : "addu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SUB:
            fprintf(out, "\t%s %s, %s, %s\n", (is_64 && ins->width != 4u) ? "dsubu" : "subu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ADDI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (is_64 && ins->width != 4u) ? "daddiu" : "addiu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_MUL:
            if (!is_64 || ins->width == 4u) {
                fprintf(out, "\tmul %s, %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\tdmult %s, %s\n\tmflo %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            }
            return;
        case MI_RV32_MULH:
            fprintf(out, "\t%s %s, %s\n\tmfhi %s\n", is_64 ? "dmult" : "mult",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_MULHU:
            fprintf(out, "\t%s %s, %s\n\tmfhi %s\n", is_64 ? "dmultu" : "multu",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_DIV:
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s $0, %s, %s\n", (is_64 && ins->width != 4u) ? "ddiv" : "div",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmflo %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_DIVU:
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s $0, %s, %s\n", (is_64 && ins->width != 4u) ? "ddivu" : "divu",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmflo %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REM:
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s $0, %s, %s\n", (is_64 && ins->width != 4u) ? "ddiv" : "div",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmfhi %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REMU:
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s $0, %s, %s\n", (is_64 && ins->width != 4u) ? "ddivu" : "divu",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmfhi %s\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
        case MI_RV32_SLT: case MI_RV32_SLTU: {
            const char *mn = (ins->op == MI_RV32_AND)  ? "and"
                           : (ins->op == MI_RV32_OR)   ? "or"
                           : (ins->op == MI_RV32_XOR)  ? "xor"
                           : (ins->op == MI_RV32_SLT)  ? "slt" : "sltu";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_SLL: case MI_RV32_SRL: case MI_RV32_SRA: {
            bool w32 = (!is_64 || ins->width == 4u);
            const char *mn = (ins->op == MI_RV32_SLL) ? (w32 ? "sllv" : "dsllv")
                           : (ins->op == MI_RV32_SRL) ? (ins->aux_id == 1u
                                                         ? (w32 ? "rotrv" : "drotrv")
                                                         : (w32 ? "srlv"  : "dsrlv"))
                                                      : (w32 ? "srav" : "dsrav");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_SLLI: case MI_RV32_SRLI: case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            bool is_rotr = (ins->op == MI_RV32_SRLI && ins->aux_id == 1u);
            if (!is_64 || ins->width == 4u) {
                const char *mn = is_rotr ? "rotr"
                               : (ins->op == MI_RV32_SLLI) ? "sll"
                               : (ins->op == MI_RV32_SRLI) ? "srl" : "sra";
                fprintf(out, "\t%s %s, %s, %u\n", mn,
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), sh & 31u);
            } else {
                sh &= 63u;
                if (sh >= 32u) {
                    const char *mn = is_rotr ? "drotr32"
                                   : (ins->op == MI_RV32_SLLI) ? "dsll32"
                                   : (ins->op == MI_RV32_SRLI) ? "dsrl32" : "dsra32";
                    fprintf(out, "\t%s %s, %s, %u\n", mn,
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), sh - 32u);
                } else {
                    const char *mn = is_rotr ? "drotr"
                                   : (ins->op == MI_RV32_SLLI) ? "dsll"
                                   : (ins->op == MI_RV32_SRLI) ? "dsrl" : "dsra";
                    fprintf(out, "\t%s %s, %s, %u\n", mn,
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), sh);
                }
            }
            return;
        }

        case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
        case MI_RV32_SLTI: case MI_RV32_SLTIU: {
            const char *mn = (ins->op == MI_RV32_ANDI)  ? "andi"
                           : (ins->op == MI_RV32_ORI)   ? "ori"
                           : (ins->op == MI_RV32_XORI)  ? "xori"
                           : (ins->op == MI_RV32_SLTI)  ? "slti" : "sltiu";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_T2_BITOP: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                fprintf(out, "\t%s %s, %s\n", (is_64 && ins->width != 4u) ? "dclz" : "clz", rd, rs);
            } else if (ins->aux_id == 2u) {
                if (is_64 && ins->width == 8u) {
                    fprintf(out, "\tdsbh %s, %s\n\tdshd %s, %s\n", rd, rs, rd, rd);
                } else {
                    fprintf(out, "\twsbh %s, %s\n", rd, rs);
                    if (ins->width == 4u) {
                        fprintf(out, "\trotr %s, %s, 16\n", rd, rd);
                    }
                }
            }
            return;
        }

        case MI_RV32_SEQZ:
            fprintf(out, "\tsltiu %s, %s, 1\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_SNEZ:
            fprintf(out, "\tsltu %s, $0, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FENCE:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    fputs("\tsync\n", out);
                    break;
            }
            return;

        case MI_RV32_ATOMIC_RMW: {
            const char *rd  = gp_name(ins->ops[0].u.preg);
            const char *ptr = gp_name(ins->ops[1].u.preg);
            const char *val = gp_name(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            fputs("\tsync\n", out);
            if ((is_64 && ins->width == 8u) || ins->width == 4u) {
                bool w64 = (is_64 && ins->width == 8u);
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, 0(%s)\n", w64 ? "lld" : "ll", rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\t%s $24, %s, %s\n", w64 ? "daddu" : "addu", rd, val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\t%s $24, %s, %s\n", w64 ? "dsubu" : "subu", rd, val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor $24, %s, %s\n",   rd, val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\t%s $24, %s, $0\n", add_p, val); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\t%s $24, 0(%s)\n", w64 ? "scd" : "sc", ptr);
                fprintf(out, "\tbeq $24, $0, %sARM_%u\n\tnop\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\t%s $1, $0, -4\n", addi_p);
                fprintf(out, "\tand $14, %s, $1\n", ptr);
                fprintf(out, "\tandi $15, %s, 3\n", ptr);
                if (target->is_big_endian) {
                    fprintf(out, "\txori $15, $15, %u\n", (unsigned)(4u - ins->width));
                }
                fprintf(out, "\tsll $15, $15, 3\n");
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tll %s, 0($14)\n", rd);
                fprintf(out, "\tsrlv $24, %s, $15\n", rd);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\taddu $24, $24, %s\n", val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubu $24, $24, %s\n", val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand $24, $24, %s\n",  val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor $24, $24, %s\n",   val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor $24, $24, %s\n",  val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\taddu $24, %s, $0\n",  val); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tandi $24, $24, %u\n", (unsigned)wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", rd);
                fprintf(out, "\tsrlv $24, $24, $15\n");
                fprintf(out, "\tandi $24, $24, %u\n", (unsigned)wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", rd);
                fprintf(out, "\tsc $24, 0($14)\n");
                fprintf(out, "\tbeq $24, $0, %sARM_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tsrlv %s, %s, $15\n", rd, rd);
                fprintf(out, "\tandi %s, %s, %u\n", rd, rd, (unsigned)wmask);
            }
            fputs("\tsync\n", out);
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            const char *r_old = gp_name(ins->ops[0].u.preg);
            const char *r_ok  = gp_name(ins->ops[1].u.preg);
            const char *ptr   = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_seq++;
            fputs("\tsync\n", out);
            if ((is_64 && ins->width == 8u) || ins->width == 4u) {
                bool w64 = (is_64 && ins->width == 8u);
                const char *cmp_exp = exp;
                if (is_64 && !w64) {
                    fprintf(out, "\tsll $25, %s, 0\n", exp);
                    cmp_exp = "$25";
                }
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, 0(%s)\n", w64 ? "lld" : "ll", r_old, ptr);
                fprintf(out, "\tbne %s, %s, %sCASF_%u\n\tnop\n", r_old, cmp_exp, lp, seq);
                fprintf(out, "\t%s $24, %s, $0\n", add_p, des);
                fprintf(out, "\t%s $24, 0(%s)\n", w64 ? "scd" : "sc", ptr);
                fprintf(out, "\tbeq $24, $0, %sCAS_%u\n\tnop\n", lp, seq);
                fprintf(out, "\t%s %s, $0, 1\n", addi_p, r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, $0, $0\n", add_p, r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\t%s $1, $0, -4\n", addi_p);
                fprintf(out, "\tand $14, %s, $1\n", ptr);
                fprintf(out, "\tandi $15, %s, 3\n", ptr);
                if (target->is_big_endian) {
                    fprintf(out, "\txori $15, $15, %u\n", (unsigned)(4u - ins->width));
                }
                fprintf(out, "\tsll $15, $15, 3\n");
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tll %s, 0($14)\n", r_old);
                fprintf(out, "\tsrlv $24, %s, $15\n", r_old);
                fprintf(out, "\tandi $24, $24, %u\n", (unsigned)wmask);
                fprintf(out, "\tandi %s, %s, %u\n", r_ok, exp, (unsigned)wmask);
                fprintf(out, "\tbne $24, %s, %sCASF_%u\n\tnop\n", r_ok, lp, seq);
                fprintf(out, "\txor $24, $24, %s\n", des);
                fprintf(out, "\tandi $24, $24, %u\n", (unsigned)wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", r_old);
                fprintf(out, "\tsc $24, 0($14)\n");
                fprintf(out, "\tbeq $24, $0, %sCAS_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tsrlv %s, %s, $15\n", r_old, r_old);
                fprintf(out, "\tandi %s, %s, %u\n", r_old, r_old, (unsigned)wmask);
                fprintf(out, "\t%s %s, $0, 1\n", addi_p, r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, $24, $0\n", add_p, r_old);
                fprintf(out, "\t%s %s, $0, $0\n", add_p, r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            }
            fputs("\tsync\n", out);
            return;
        }

        case MI_RV32_FMV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                if (is_64 && ins->width == 16u) {
                    fprintf(out, "\tmove.v %s, %s\n",
                            msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg));
                } else {
                    fprintf(out, "\t%s %s, %s\n", ins->width == 4u ? "mov.s" : "mov.d",
                            fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
                }
            }
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\t%s %s, %s\n", (!is_64 || ins->width == 4u) ? "mtc1" : "dmtc1",
                    gp_name(ins->ops[1].u.preg), fp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\t%s %s, %s\n", (!is_64 || ins->width == 4u) ? "mfc1" : "dmfc1",
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            const char *fd = fp_name(ins->ops[0].u.preg);
            if (is_64) {
                if (bits == 0u) {
                    fprintf(out, "\tdmtc1 $0, %s\n", fd);
                } else {
                    emit_li64(out, "$1", ins->ops[1].u.imm);
                    fprintf(out, "\tdmtc1 $1, %s\n", fd);
                }
            } else {
                if (bits == 0u) {
                    fprintf(out, "\tmtc1 $0, %s\n\tmthc1 $0, %s\n", fd, fd);
                } else {
                    uint32_t cid = add_f64_const(ctx, bits);
                    fprintf(out, "\tlui $1, %%hi(%sFC%u_%u)\n", lp, mf->fn_index, cid);
                    fprintf(out, "\tldc1 %s, %%lo(%sFC%u_%u)($1)\n", fd, lp, mf->fn_index, cid);
                }
            }
            return;
        }

        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL: case MI_RV32_FDIV: {
            const char *mn = (ins->op == MI_RV32_FADD) ? "add"
                           : (ins->op == MI_RV32_FSUB) ? "sub"
                           : (ins->op == MI_RV32_FMUL) ? "mul" : "div";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_FNEG: case MI_RV32_FABS: case MI_RV32_FSQRT: {
            const char *mn = (ins->op == MI_RV32_FNEG) ? "neg"
                           : (ins->op == MI_RV32_FABS) ? "abs" : "sqrt";
            fprintf(out, "\t%s.%c %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_T2_MUL_WIDE:
            fprintf(out, "\t%s %s, %s\n\tmflo %s\n\tmfhi %s\n",
                    is_64 ? (ins->is_signed ? "dmult" : "dmultu")
                          : (ins->is_signed ? "mult"  : "multu"),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg),
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_EXT:
            if (ins->is_signed && ins->width == 1u) {
                fprintf(out, "\tseb %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            } else if (ins->is_signed && ins->width == 2u) {
                fprintf(out, "\tseh %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            } else if (is_64 && !ins->is_signed && ins->width == 4u) {
                fprintf(out, "\tdext %s, %s, 0, 32\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tandi %s, %s, %u\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        ins->width == 1u ? 0xFFu : 0xFFFFu);
            }
            return;

        case MI_T2_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            if (d == tv) {
                if (d != fv) fprintf(out, "\tmovz %s, %s, %s\n", gp_name(d), gp_name(fv), gp_name(cond));
            } else if (d == fv) {
                fprintf(out, "\tmovn %s, %s, %s\n", gp_name(d), gp_name(tv), gp_name(cond));
            } else if (d == cond) {
                fprintf(out, "\t%s $1, %s, $0\n", add_p, gp_name(cond));
                fprintf(out, "\t%s %s, %s, $0\n", add_p, gp_name(d), gp_name(fv));
                fprintf(out, "\tmovn %s, %s, $1\n", gp_name(d), gp_name(tv));
            } else {
                fprintf(out, "\t%s %s, %s, $0\n", add_p, gp_name(d), gp_name(fv));
                fprintf(out, "\tmovn %s, %s, %s\n", gp_name(d), gp_name(tv), gp_name(cond));
            }
            return;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg;
            MPReg fv = ins->ops[3].u.preg;
            char fc = (ins->width == 4u) ? 's' : 'd';
            if (d == tv) {
                if (d != fv) fprintf(out, "\tmovz.%c %s, %s, %s\n", fc, fp_name(d), fp_name(fv), gp_name(cond));
            } else if (d == fv) {
                fprintf(out, "\tmovn.%c %s, %s, %s\n", fc, fp_name(d), fp_name(tv), gp_name(cond));
            } else {
                fprintf(out, "\tmov.%c %s, %s\n", fc, fp_name(d), fp_name(fv));
                fprintf(out, "\tmovn.%c %s, %s, %s\n", fc, fp_name(d), fp_name(tv), gp_name(cond));
            }
            return;
        }

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            const char *mn = ((ins->aux_id & 2u) != 0u) ? "c.ueq"
                           : (ins->op == MI_RV32_FEQ) ? "c.eq"
                           : (ins->op == MI_RV32_FLT) ? "c.olt" : "c.ole";
            const char *rd = gp_name(ins->ops[0].u.preg);
            fprintf(out, "\t%s.%c %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            fprintf(out, "\t%s %s, $0, $0\n", add_p, rd);
            fprintf(out, "\t%s $1, $0, 1\n", addi_p);
            fprintf(out, "\t%s %s, $1, $fcc0\n", ((ins->aux_id & 1u) != 0u) ? "movf" : "movt", rd);
            return;
        }

        case MI_T2_BCI: {
            const char *rs1 = gp_name(ins->ops[0].u.preg);
            int64_t imm     = ins->ops[1].u.imm;
            MCond mc        = ins->ops[2].u.cond;
            uint32_t dst_b  = redir_blk(ctx, ins->ops[3].u.block_id);
            bool is_u    = (mc == MCOND_CC || mc == MCOND_CS);
            bool want_ne = (mc == MCOND_LT || mc == MCOND_CC);
            fprintf(out, "\t%s $1, %s, %" PRId64 "\n", is_u ? "sltiu" : "slti", rs1, imm);
            emit_branch_cond(ctx, mf, want_ne ? MCOND_NE : MCOND_EQ, MIPS_AT, MIPS_ZERO, dst_b);
            return;
        }

        case MI_T2_FBC: {
            static const char *const FCMP_MN[4] = { "c.eq", "c.ueq", "c.olt", "c.ole" };
            const char *fa = fp_name(ins->ops[0].u.preg);
            const char *fb = fp_name(ins->ops[1].u.preg);
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            MipsFbcPlan fp = mips_plan_fbc(ins->ops[2].u.cond, ins->aux_id != 0u);
            char fc = (ins->width == 4u) ? 's' : 'd';
            fprintf(out, "\t%s.%c %s, %s\n", FCMP_MN[fp.op], fc,
                    fp.swap ? fb : fa, fp.swap ? fa : fb);
            emit_mips_bc1(ctx, mf, fp.on_true, dst_b);
            return;
        }

        case MI_RV32_FCVT_S_D:
            fprintf(out, "\tcvt.s.d %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_D_S:
            fprintf(out, "\tcvt.d.s %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_F_W: {
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                fprintf(out, "\t%s %s, $f23\n", i64 ? "dmtc1" : "mtc1", rs);
                fprintf(out, "\tcvt.%c.%c %s, $f23\n", ins->width == 4u ? 's' : 'd', i64 ? 'l' : 'w', fd);
            } else {
                fprintf(out, "\tmtc1 %s, $f18\n", rs);
                fprintf(out, "\tcvt.%c.w %s, $f18\n", ins->width == 4u ? 's' : 'd', fd);
            }
            return;
        }

        case MI_RV32_FCVT_F_WU: {
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                if (!i64) {
                    fprintf(out, "\tdext $1, %s, 0, 32\n", rs);
                    fprintf(out, "\tdmtc1 $1, $f23\n");
                    fprintf(out, "\tcvt.%c.l %s, $f23\n", ins->width == 4u ? 's' : 'd', fd);
                } else {
                    uint32_t seq = ctx->local_seq++;
                    char fc = (ins->width == 4u) ? 's' : 'd';
                    fprintf(out, "\tbgez %s, %sU64F_%u\n\tnop\n", rs, lp, seq);
                    fprintf(out, "\tdsrl $1, %s, 1\n", rs);
                    fprintf(out, "\tandi $24, %s, 1\n", rs);
                    fprintf(out, "\tor $1, $1, $24\n");
                    fprintf(out, "\tdmtc1 $1, $f23\n");
                    fprintf(out, "\tcvt.%c.l %s, $f23\n", fc, fd);
                    fprintf(out, "\tadd.%c %s, %s, %s\n", fc, fd, fd, fd);
                    fprintf(out, "\tb %sU64FD_%u\n\tnop\n", lp, seq);
                    fprintf(out, "%sU64F_%u:\n", lp, seq);
                    fprintf(out, "\tdmtc1 %s, $f23\n", rs);
                    fprintf(out, "\tcvt.%c.l %s, $f23\n", fc, fd);
                    fprintf(out, "%sU64FD_%u:\n", lp, seq);
                }
            } else {
                uint32_t seq = ctx->local_seq++;
                uint32_t cid = add_f64_const(ctx, UINT64_C(0x41F0000000000000)); /* 4294967296.0 */
                fprintf(out, "\tmtc1 %s, $f18\n", rs);
                fprintf(out, "\tcvt.d.w %s, $f18\n", fd);
                fprintf(out, "\tbgez %s, %sU2F_%u\n\tnop\n", rs, lp, seq);
                fprintf(out, "\tlui $1, %%hi(%sFC%u_%u)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tldc1 $f18, %%lo(%sFC%u_%u)($1)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tadd.d %s, %s, $f18\n", fd, fd);
                fprintf(out, "%sU2F_%u:\n", lp, seq);
                if (ins->width == 4u) {
                    fprintf(out, "\tcvt.s.d %s, %s\n", fd, fd);
                }
            }
            return;
        }

        case MI_RV32_FCVT_W_F: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                fprintf(out, "\ttrunc.%c.%c $f23, %s\n", i64 ? 'l' : 'w', ins->width == 4u ? 's' : 'd', fs);
                fprintf(out, "\t%s %s, $f23\n", i64 ? "dmfc1" : "mfc1", rd);
            } else {
                fprintf(out, "\ttrunc.w.%c $f18, %s\n", ins->width == 4u ? 's' : 'd', fs);
                fprintf(out, "\tmfc1 %s, $f18\n", rd);
            }
            return;
        }

        case MI_RV32_FCVT_WU_F: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                if (!i64) {
                    fprintf(out, "\ttrunc.l.%c $f23, %s\n", ins->width == 4u ? 's' : 'd', fs);
                    fprintf(out, "\tdmfc1 %s, $f23\n", rd);
                    fprintf(out, "\tsll %s, %s, 0\n", rd, rd);
                } else {
                    uint32_t seq = ctx->local_seq++;
                    if (ins->width == 4u) fprintf(out, "\tcvt.d.s $f23, %s\n", fs);
                    else                  fprintf(out, "\tmov.d $f23, %s\n", fs);
                    emit_li64(out, "$1", (int64_t)UINT64_C(0x43E0000000000000));
                    fprintf(out, "\tdmtc1 $1, $f22\n");
                    fprintf(out, "\tc.olt.d $f23, $f22\n");
                    fprintf(out, "\tbc1t %sF2U64_%u\n\tnop\n", lp, seq);
                    fprintf(out, "\tsub.d $f23, $f23, $f22\n");
                    fprintf(out, "\ttrunc.l.d $f23, $f23\n");
                    fprintf(out, "\tdmfc1 %s, $f23\n", rd);
                    fprintf(out, "\tdaddiu $1, $0, 1\n\tdsll32 $1, $1, 31\n");
                    fprintf(out, "\txor %s, %s, $1\n", rd, rd);
                    fprintf(out, "\tb %sF2U64D_%u\n\tnop\n", lp, seq);
                    fprintf(out, "%sF2U64_%u:\n", lp, seq);
                    fprintf(out, "\ttrunc.l.d $f23, $f23\n");
                    fprintf(out, "\tdmfc1 %s, $f23\n", rd);
                    fprintf(out, "%sF2U64D_%u:\n", lp, seq);
                }
            } else {
                uint32_t seq = ctx->local_seq++;
                uint32_t cid = add_f64_const(ctx, UINT64_C(0x41E0000000000000)); /* 2147483648.0 */
                if (ins->width == 4u) fprintf(out, "\tcvt.d.s $f18, %s\n", fs);
                else                  fprintf(out, "\tmov.d $f18, %s\n", fs);
                fprintf(out, "\tlui $1, %%hi(%sFC%u_%u)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tldc1 $f16, %%lo(%sFC%u_%u)($1)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tc.olt.d $f18, $f16\n");
                fprintf(out, "\tbc1t %sF2U_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tsub.d $f18, $f18, $f16\n");
                fprintf(out, "\ttrunc.w.d $f18, $f18\n");
                fprintf(out, "\tmfc1 %s, $f18\n", rd);
                fprintf(out, "\tlui $1, 32768\n");
                fprintf(out, "\txor %s, %s, $1\n", rd, rd);
                fprintf(out, "\tb %sF2UD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sF2U_%u:\n", lp, seq);
                fprintf(out, "\ttrunc.w.d $f18, $f18\n");
                fprintf(out, "\tmfc1 %s, $f18\n", rd);
                fprintf(out, "%sF2UD_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_J:
            fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC:
            emit_branch_cond(ctx, mf, ins->ops[0].u.cond,
                             ins->ops[1].u.preg, ins->ops[2].u.preg,
                             redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_RV32_CALL: {
            const char *cname = ins->ops[0].u.sym.name;
            if (!pir_asm_mips_needs_sym_quote(cname) && pir_asm_is_bare_ident(cname, false, false)) {
                fprintf(out, "\tjal %s\n\tnop\n", cname);
            } else {
                fputs("\tlui $25, %hi(", out);
                mips_emit_sym(out, target, cname);
                fprintf(out, ")\n\t%s $25, $25, %%lo(", addi_p);
                mips_emit_sym(out, target, cname);
                fputs(")\n\tjalr $25\n\tnop\n", out);
            }
            return;
        }

        case MI_RV32_CALL_IND:
            fprintf(out, "\tjalr %s\n\tnop\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            const char *rv = gp_name(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            if (!is_64) {
                const char *idx_r = "$24";
                if (jt->min_val == 0) {
                    idx_r = rv;
                } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                    fprintf(out, "\taddiu $24, %s, %" PRId64 "\n", rv, -jt->min_val);
                } else {
                    emit_li32(out, "$25", jt->min_val);
                    fprintf(out, "\tsubu $24, %s, $25\n", rv);
                }
                if (!ctx->need_branch_relax && jt->num_entries <= 32767u) {
                    fprintf(out, "\tsltiu $1, %s, %u\n", idx_r, jt->num_entries);
                    fprintf(out, "\tbeq $1, $0, %sBB%u_%u\n", lp, mf->fn_index, def_b);
                    fprintf(out, "\tsll $24, %s, 2\n", idx_r);
                } else {
                    if (jt->min_val == 0) fprintf(out, "\taddu $24, %s, $0\n", rv);
                    emit_li32(out, "$25", (int64_t)jt->num_entries);
                    emit_branch_cond(ctx, mf, MCOND_CS, MIPS_T8, MIPS_T9, def_b);
                    fprintf(out, "\tsll $24, $24, 2\n");
                }
                fprintf(out, "\tlui $25, %%hi(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
                fprintf(out, "\taddiu $25, $25, %%lo(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
                fprintf(out, "\taddu $24, $25, $24\n");
                fprintf(out, "\tlw $1, 0($24)\n");
                fprintf(out, "\taddu $1, $25, $1\n");
                fprintf(out, "\tjr $1\n\tnop\n");
            } else {
                if (jt->min_val == 0) {
                    fprintf(out, "\tdaddu $24, %s, $0\n", rv);
                } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                    fprintf(out, "\tdaddiu $24, %s, %" PRId64 "\n", rv, -jt->min_val);
                } else {
                    emit_li64(out, "$25", jt->min_val);
                    fprintf(out, "\tdsubu $24, %s, $25\n", rv);
                }
                emit_li64(out, "$25", (int64_t)jt->num_entries);
                emit_branch_cond(ctx, mf, MCOND_CS, MIPS_T8, MIPS_T9, def_b);
                fprintf(out, "\tlui $25, %%hi(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
                fprintf(out, "\tdaddiu $25, $25, %%lo(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
                fprintf(out, "\tdsll $24, $24, 2\n");
                fprintf(out, "\tdaddu $24, $25, $24\n");
                fprintf(out, "\tlw $1, 0($24)\n");
                fprintf(out, "\tdaddu $1, $25, $1\n");
                fprintf(out, "\tjr $1\n\tnop\n");
            }
            return;
        }

        case MI_RV32_RET:
            fputs("\tjr $ra\n\tnop\n", out);
            return;

        case MI_RV32_UNIMP:
            fputs("\tbreak\n", out);
            return;

        case MI_VEC_LD:
            if (!is_64) break;
            {
                const char *wd = msa_name(ins->ops[0].u.preg);
                const char *base = gp_name(ins->ops[1].u.preg);
                int64_t disp = ins->ops[2].u.imm;
                if (ins->width == 8u) {
                    const char *breg = base;
                    int64_t d = disp;
                    if (ins->aux_id != 0u) {
                        if (!mips64_unaligned_8b_disp_fits(d)) {
                            if (d >= -32768 && d <= 32767) {
                                fprintf(out, "\tdaddiu $24, %s, %" PRId64 "\n", base, d);
                            } else {
                                emit_li64(out, "$24", d);
                                fprintf(out, "\tdaddu $24, %s, $24\n", base);
                            }
                            breg = "$24";
                            d = 0;
                        }
                        int64_t l_off = 0, r_off = 0;
                        mips64_unaligned_8b_offsets(target->is_big_endian, d, &l_off, &r_off);
                        fprintf(out, "\tldl $1, %" PRId64 "(%s)\n", l_off, breg);
                        fprintf(out, "\tldr $1, %" PRId64 "(%s)\n", r_off, breg);
                    } else {
                        if (d < -32768 || d > 32767) {
                            emit_li64(out, "$1", d);
                            fprintf(out, "\tdaddu $1, %s, $1\n", base);
                            breg = "$1";
                            d = 0;
                        }
                        fprintf(out, "\tld $1, %" PRId64 "(%s)\n", d, breg);
                    }
                    fprintf(out, "\tinsert.d %s[0], $1\n", wd);
                    if (target->is_big_endian && ins->arr != MARR_2D) {
                        emit_msa_be_swap(out, ins->arr, wd, wd);
                    }
                } else {
                    uint32_t df = mips64_msa_arr_df(ins->arr);
                    if (mips64_msa_mi10_fits(disp, df)) {
                        fprintf(out, "\tld.%c %s, %" PRId64 "(%s)\n", msa_df_ch(df), wd, disp, base);
                    } else {
                        if (disp >= -32768 && disp <= 32767) {
                            fprintf(out, "\tdaddiu $1, %s, %" PRId64 "\n", base, disp);
                        } else {
                            emit_li64(out, "$1", disp);
                            fprintf(out, "\tdaddu $1, %s, $1\n", base);
                        }
                        fprintf(out, "\tld.%c %s, 0($1)\n", msa_df_ch(df), wd);
                    }
                }
                return;
            }

        case MI_VEC_ST:
            if (!is_64) break;
            {
                const char *ws = msa_name(ins->ops[0].u.preg);
                const char *base = gp_name(ins->ops[1].u.preg);
                int64_t disp = ins->ops[2].u.imm;
                if (ins->width == 8u) {
                    const char *breg = base;
                    int64_t d = disp;
                    bool disp_ok = (ins->aux_id != 0u)
                                   ? mips64_unaligned_8b_disp_fits(d)
                                   : (d >= -32768 && d <= 32767);
                    if (!disp_ok) {
                        if (d >= -32768 && d <= 32767) {
                            fprintf(out, "\tdaddiu $24, %s, %" PRId64 "\n", base, d);
                        } else {
                            emit_li64(out, "$24", d);
                            fprintf(out, "\tdaddu $24, %s, $24\n", base);
                        }
                        breg = "$24";
                        d = 0;
                    }
                    if (target->is_big_endian && ins->arr != MARR_2D) {
                        emit_msa_be_swap(out, ins->arr, "$w23", ws);
                        fputs("\tcopy_s.d $1, $w23[0]\n", out);
                    } else {
                        fprintf(out, "\tcopy_s.d $1, %s[0]\n", ws);
                    }
                    if (ins->aux_id != 0u) {
                        int64_t l_off = 0, r_off = 0;
                        mips64_unaligned_8b_offsets(target->is_big_endian, d, &l_off, &r_off);
                        fprintf(out, "\tsdl $1, %" PRId64 "(%s)\n", l_off, breg);
                        fprintf(out, "\tsdr $1, %" PRId64 "(%s)\n", r_off, breg);
                    } else {
                        fprintf(out, "\tsd $1, %" PRId64 "(%s)\n", d, breg);
                    }
                } else {
                    uint32_t df = mips64_msa_arr_df(ins->arr);
                    if (mips64_msa_mi10_fits(disp, df)) {
                        fprintf(out, "\tst.%c %s, %" PRId64 "(%s)\n", msa_df_ch(df), ws, disp, base);
                    } else {
                        if (disp >= -32768 && disp <= 32767) {
                            fprintf(out, "\tdaddiu $1, %s, %" PRId64 "\n", base, disp);
                        } else {
                            emit_li64(out, "$1", disp);
                            fprintf(out, "\tdaddu $1, %s, $1\n", base);
                        }
                        fprintf(out, "\tst.%c %s, 0($1)\n", msa_df_ch(df), ws);
                    }
                }
                return;
            }

        case MI_VEC_ZERO:
            if (!is_64) break;
            fprintf(out, "\tldi.b %s, 0\n", msa_name(ins->ops[0].u.preg));
            return;

        case MI_VEC_SPLAT:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                if (ins->aux_id != 0u) {
                    fprintf(out, "\tsplati.%c %s, %s[0]\n", msa_df_ch(df),
                            msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg));
                } else {
                    fprintf(out, "\tfill.%c %s, %s\n", msa_df_ch(df),
                            msa_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
                return;
            }

        case MI_VEC_EXTRACT:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                uint32_t lane = (uint32_t)ins->ops[2].u.imm;
                if (ins->aux_id != 0u) {
                    fprintf(out, "\tsplati.%c %s, %s[%u]\n", msa_df_ch(df),
                            msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), lane);
                } else if (df == 3u || ins->is_signed) {
                    fprintf(out, "\tcopy_s.%c %s, %s[%u]\n", msa_df_ch(df),
                            gp_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), lane);
                } else {
                    fprintf(out, "\tcopy_u.%c %s, %s[%u]\n", msa_df_ch(df),
                            gp_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), lane);
                }
                return;
            }

        case MI_VEC_INSERT:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                MPReg d = ins->ops[0].u.preg;
                MPReg s = ins->ops[1].u.preg;
                MPReg e = ins->ops[2].u.preg;
                uint32_t lane = (uint32_t)ins->ops[3].u.imm;
                if (ins->aux_id != 0u) {
                    fprintf(out, "\t%s $1, %s\n", (df == 3u) ? "dmfc1" : "mfc1", fp_name(e));
                    if (d != s) fprintf(out, "\tmove.v %s, %s\n", msa_name(d), msa_name(s));
                    fprintf(out, "\tinsert.%c %s[%u], $1\n", msa_df_ch(df), msa_name(d), lane);
                } else {
                    if (d != s) fprintf(out, "\tmove.v %s, %s\n", msa_name(d), msa_name(s));
                    fprintf(out, "\tinsert.%c %s[%u], %s\n", msa_df_ch(df), msa_name(d), lane, gp_name(e));
                }
                return;
            }

        case MI_VEC_SHUFFLE:
            if (!is_64) break;
            emit_li64(out, "$1", ins->ops[3].u.imm);
            fputs("\tinsert.d $w23[0], $1\n", out);
            emit_li64(out, "$1", ins->ops[4].u.imm);
            fputs("\tinsert.d $w23[1], $1\n", out);
            fprintf(out, "\tvshf.b $w23, %s, %s\n",
                    msa_name(ins->ops[2].u.preg), msa_name(ins->ops[1].u.preg));
            fprintf(out, "\tmove.v %s, $w23\n", msa_name(ins->ops[0].u.preg));
            return;

        case MI_VEC_ADD: case MI_VEC_SUB: case MI_VEC_MUL:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                const char *mn = (ins->op == MI_VEC_ADD) ? "addv"
                               : (ins->op == MI_VEC_SUB) ? "subv" : "mulv";
                fprintf(out, "\t%s.%c %s, %s, %s\n", mn, msa_df_ch(df),
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), msa_name(ins->ops[2].u.preg));
                return;
            }

        case MI_VEC_NEG:
            if (!is_64) break;
            fputs("\tldi.b $w23, 0\n", out);
            fprintf(out, "\tsubv.%c %s, $w23, %s\n", msa_df_ch(mips64_msa_arr_df(ins->arr)),
                    msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg));
            return;

        case MI_VEC_AND: case MI_VEC_OR: case MI_VEC_XOR:
            if (!is_64) break;
            {
                const char *mn = (ins->op == MI_VEC_AND) ? "and.v"
                               : (ins->op == MI_VEC_OR)  ? "or.v" : "xor.v";
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), msa_name(ins->ops[2].u.preg));
                return;
            }

        case MI_VEC_SHL: case MI_VEC_SHR: case MI_VEC_SAR:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                const char *mn = (ins->op == MI_VEC_SHL) ? "sll"
                               : (ins->op == MI_VEC_SHR) ? "srl" : "sra";
                fprintf(out, "\t%s.%c %s, %s, %s\n", mn, msa_df_ch(df),
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), msa_name(ins->ops[2].u.preg));
                return;
            }

        case MI_VEC_CMP:
            if (!is_64) break;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                char cch = msa_df_ch(df);
                const char *wd = msa_name(ins->ops[0].u.preg);
                const char *wa = msa_name(ins->ops[1].u.preg);
                const char *wb = msa_name(ins->ops[2].u.preg);
                switch ((unsigned)ins->ops[3].u.cond) {
                    case MCOND_EQ: fprintf(out, "\tceq.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                    case MCOND_NE:
                        fprintf(out, "\tceq.%c %s, %s, %s\n", cch, wd, wa, wb);
                        fprintf(out, "\tnor.v %s, %s, %s\n", wd, wd, wd);
                        break;
                    case MCOND_LT: fprintf(out, "\tclt_s.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                    case MCOND_LE: fprintf(out, "\tcle_s.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                    case MCOND_GT: fprintf(out, "\tclt_s.%c %s, %s, %s\n", cch, wd, wb, wa); break;
                    case MCOND_GE: fprintf(out, "\tcle_s.%c %s, %s, %s\n", cch, wd, wb, wa); break;
                    case MCOND_CC: fprintf(out, "\tclt_u.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                    case MCOND_LS: fprintf(out, "\tcle_u.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                    case MCOND_HI: fprintf(out, "\tclt_u.%c %s, %s, %s\n", cch, wd, wb, wa); break;
                    case MCOND_CS: fprintf(out, "\tcle_u.%c %s, %s, %s\n", cch, wd, wb, wa); break;
                    default:       fprintf(out, "\tceq.%c %s, %s, %s\n", cch, wd, wa, wb); break;
                }
                return;
            }

        case MI_VEC_SELECT:
            if (!is_64) break;
            {
                MPReg d  = ins->ops[0].u.preg;
                MPReg mk = ins->ops[1].u.preg;
                MPReg tv = ins->ops[2].u.preg;
                MPReg fv = ins->ops[3].u.preg;
                if (d != fv && d != tv) {
                    if (d != mk) fprintf(out, "\tmove.v %s, %s\n", msa_name(d), msa_name(mk));
                    fprintf(out, "\tbsel.v %s, %s, %s\n", msa_name(d), msa_name(fv), msa_name(tv));
                } else {
                    fprintf(out, "\tmove.v $w23, %s\n", msa_name(mk));
                    fprintf(out, "\tbsel.v $w23, %s, %s\n", msa_name(fv), msa_name(tv));
                    fprintf(out, "\tmove.v %s, $w23\n", msa_name(d));
                }
                return;
            }

        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV:
            if (!is_64) break;
            {
                char fc = (ins->arr == MARR_2D) ? 'd' : 'w';
                const char *mn = (ins->op == MI_VEC_FADD) ? "fadd"
                               : (ins->op == MI_VEC_FSUB) ? "fsub"
                               : (ins->op == MI_VEC_FMUL) ? "fmul" : "fdiv";
                fprintf(out, "\t%s.%c %s, %s, %s\n", mn, fc,
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), msa_name(ins->ops[2].u.preg));
                return;
            }

        case MI_VEC_FNEG:
            if (!is_64) break;
            {
                bool is_d = (ins->arr == MARR_2D);
                fprintf(out, "\tbnegi.%c %s, %s, %u\n", is_d ? 'd' : 'w',
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), is_d ? 63u : 31u);
                return;
            }

        case MI_VEC_FABS:
            if (!is_64) break;
            {
                bool is_d = (ins->arr == MARR_2D);
                fprintf(out, "\tbclri.%c %s, %s, %u\n", is_d ? 'd' : 'w',
                        msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg), is_d ? 63u : 31u);
                return;
            }

        case MI_VEC_FSQRT:
            if (!is_64) break;
            fprintf(out, "\tfsqrt.%c %s, %s\n", (ins->arr == MARR_2D) ? 'd' : 'w',
                    msa_name(ins->ops[0].u.preg), msa_name(ins->ops[1].u.preg));
            return;

        case MI_VEC_FCMP:
            if (!is_64) break;
            {
                static const char *const VFCMP_MN[8] = {
                    "fceq", "fcueq", "fcne", "fcune", "fclt", "fcult", "fcle", "fcule"
                };
                char fc = (ins->arr == MARR_2D) ? 'd' : 'w';
                const char *wd = msa_name(ins->ops[0].u.preg);
                const char *wa = msa_name(ins->ops[1].u.preg);
                const char *wb = msa_name(ins->ops[2].u.preg);
                Mips64VecFcmpPlan vp = mips64_plan_vec_fcmp(ins->ops[3].u.cond, ins->aux_id != 0u);
                fprintf(out, "\t%s.%c %s, %s, %s\n", VFCMP_MN[vp.op], fc, wd,
                        vp.swap ? wb : wa, vp.swap ? wa : wb);
                return;
            }

        case MI_VEC_CVT:
            if (!is_64) break;
            {
                const char *wd = msa_name(ins->ops[0].u.preg);
                const char *ws = msa_name(ins->ops[1].u.preg);
                switch ((PirVecCvtKind)ins->aux_id) {
                    case PIR_VCVT_SEXT_B2H:
                        fprintf(out, "\tclti_s.b $w23, %s, 0\n\tilvr.b %s, $w23, %s\n", ws, wd, ws);
                        break;
                    case PIR_VCVT_SEXT_H2W:
                        fprintf(out, "\tclti_s.h $w23, %s, 0\n\tilvr.h %s, $w23, %s\n", ws, wd, ws);
                        break;
                    case PIR_VCVT_SEXT_W2D:
                        fprintf(out, "\tclti_s.w $w23, %s, 0\n\tilvr.w %s, $w23, %s\n", ws, wd, ws);
                        break;
                    case PIR_VCVT_ZEXT_B2H:
                        fprintf(out, "\tldi.b $w23, 0\n\tilvr.b %s, $w23, %s\n", wd, ws);
                        break;
                    case PIR_VCVT_ZEXT_H2W:
                        fprintf(out, "\tldi.b $w23, 0\n\tilvr.h %s, $w23, %s\n", wd, ws);
                        break;
                    case PIR_VCVT_ZEXT_W2D:
                        fprintf(out, "\tldi.b $w23, 0\n\tilvr.w %s, $w23, %s\n", wd, ws);
                        break;
                    case PIR_VCVT_TRUNC_H2B:   fprintf(out, "\tpckev.b %s, %s, %s\n", wd, ws, ws); break;
                    case PIR_VCVT_TRUNC_W2H:   fprintf(out, "\tpckev.h %s, %s, %s\n", wd, ws, ws); break;
                    case PIR_VCVT_TRUNC_D2W:   fprintf(out, "\tpckev.w %s, %s, %s\n", wd, ws, ws); break;
                    case PIR_VCVT_SITOFP_W2S:  fprintf(out, "\tffint_s.w %s, %s\n", wd, ws); break;
                    case PIR_VCVT_UITOFP_W2S:  fprintf(out, "\tffint_u.w %s, %s\n", wd, ws); break;
                    case PIR_VCVT_SITOFP_D2D:  fprintf(out, "\tffint_s.d %s, %s\n", wd, ws); break;
                    case PIR_VCVT_UITOFP_D2D:  fprintf(out, "\tffint_u.d %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPTOSI_S2W:  fprintf(out, "\tftrunc_s.w %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPTOUI_S2W:  fprintf(out, "\tftrunc_u.w %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPTOSI_D2D:  fprintf(out, "\tftrunc_s.d %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPTOUI_D2D:  fprintf(out, "\tftrunc_u.d %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPEXT_S2D:   fprintf(out, "\tfexupr.d %s, %s\n", wd, ws); break;
                    case PIR_VCVT_FPTRUNC_D2S: fprintf(out, "\tfexdo.w %s, %s, %s\n", wd, ws, ws); break;
                    case PIR_VCVT_NONE:        break;
                }
                return;
            }

        case MI_VEC_FROM_GP:
            if (!is_64) break;
            {
                const char *wd = msa_name(ins->ops[0].u.preg);
                fprintf(out, "\tinsert.d %s[0], %s\n", wd, gp_name(ins->ops[1].u.preg));
                if (ins->op_count >= 3u) {
                    fprintf(out, "\tinsert.d %s[1], %s\n", wd, gp_name(ins->ops[2].u.preg));
                }
                if (target->is_big_endian && ins->arr != MARR_2D) {
                    emit_msa_be_swap(out, ins->arr, wd, wd);
                }
                return;
            }

        case MI_VEC_TO_GP:
            if (!is_64) break;
            {
                const char *rd = gp_name(ins->ops[0].u.preg);
                const char *ws = msa_name(ins->ops[1].u.preg);
                uint32_t word = (uint32_t)ins->ops[2].u.imm & 1u;
                if (target->is_big_endian && ins->arr != MARR_2D) {
                    emit_msa_be_swap(out, ins->arr, "$w23", ws);
                    fprintf(out, "\tcopy_s.d %s, $w23[%u]\n", rd, word);
                } else {
                    fprintf(out, "\tcopy_s.d %s, %s[%u]\n", rd, ws, word);
                }
                return;
            }

        case MI_VEC_ABI_COPY:
            if (!is_64) break;
            {
                const char *vr = msa_name(ins->ops[0].u.preg);
                const char *ar = MIPS_MSA_NAMES[ins->aux_id & 31u];
                if (ins->aux_width == 0u) {
                    if (strcmp(vr, ar) != 0) fprintf(out, "\tmove.v %s, %s\n", vr, ar);
                } else {
                    if (strcmp(ar, vr) != 0) fprintf(out, "\tmove.v %s, %s\n", ar, vr);
                }
                return;
            }

        default:
            break;
    }
    pir_asm_unexpected_op(is_64 ? "mips64" : "mips32", ins->op);
}

static bool mips_touches_hilo(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_RV32_MUL: case MI_RV32_MULH: case MI_RV32_MULHU: case MI_T2_MUL_WIDE:
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM:   case MI_RV32_REMU:
            return true;
        default:
            return false;
    }
}

static bool mips_li_is_single(int64_t val, bool is_64) {
    if (!is_64) {
        uint32_t u = (uint32_t)val;
        int32_t  s = (int32_t)u;
        return u == 0u || (s >= -32768 && s <= 32767) || u <= 0xFFFFu || (u & 0xFFFFu) == 0u;
    }
    uint64_t u = (uint64_t)val;
    if (val >= -32768 && val <= 32767) return true;
    if (u <= 0xFFFFu) return true;
    if (u <= 0x7FFFFFFFu && (u & 0xFFFFu) == 0u) return true;
    if ((u >> 31u) == UINT64_C(0x1FFFFFFFF) && (u & 0xFFFFu) == 0u) return true;
    return false;
}

static bool mips_can_fill_delay_slot(const MInst *ins, bool is_64) {
    switch ((unsigned)ins->op) {
        case MI_RV32_MV:
            return ins->op_count >= 2u && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_RV32_FMV_RR:
            return is_64 && ins->op_count >= 2u && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_RV32_LI:
            return mips_li_is_single(ins->ops[1].u.imm, is_64);
        case MI_RV32_LOAD_IMM_F64:
            return is_64 && ins->ops[1].u.imm == 0;
        case MI_RV32_MUL:
            return !is_64 || ins->width == 4u;
        case MI_RV32_ADD:   case MI_RV32_SUB:
        case MI_RV32_AND:   case MI_RV32_OR:    case MI_RV32_XOR:
        case MI_RV32_SLL:   case MI_RV32_SRL:   case MI_RV32_SRA:
        case MI_RV32_SLT:   case MI_RV32_SLTU:
        case MI_RV32_ADDI:  case MI_RV32_ANDI:  case MI_RV32_ORI:   case MI_RV32_XORI:
        case MI_RV32_SLLI:  case MI_RV32_SRLI:  case MI_RV32_SRAI:
        case MI_RV32_SLTI:  case MI_RV32_SLTIU:
        case MI_RV32_SEQZ:  case MI_RV32_SNEZ:
        case MI_T2_EXT:     case MI_RV32_MOV_SP:
        case MI_RV32_ST:    case MI_RV32_FST:
        case MI_RV32_LD:    case MI_RV32_FLD:
            return true;
        case MI_RV32_FADD:  case MI_RV32_FSUB:  case MI_RV32_FMUL:  case MI_RV32_FDIV:
        case MI_RV32_FNEG:  case MI_RV32_FABS:  case MI_RV32_FSQRT:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FMV_W_X:  case MI_RV32_FMV_X_W:
            return is_64;
        default:
            return false;
    }
}

static void emit_branch_with_ds(MipsAsmCtx *ctx, const MFunc *mf, const MInst *br,
                                const MInst *ds) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);

    if (br->op == MI_RV32_J) {
        fprintf(out, "\tj %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, br->ops[0].u.block_id));
        if (ds) emit_inst(ctx, mf, ds); else fputs("\tnop\n", out);
        return;
    }
    if (br->op == MI_RV32_RET) {
        fputs("\tjr $ra\n", out);
        if (ds) emit_inst(ctx, mf, ds); else fputs("\tnop\n", out);
        return;
    }
    if (br->op == MI_T2_BCI && !ctx->need_branch_relax) {
        const char *rs1 = gp_name(br->ops[0].u.preg);
        int64_t imm     = br->ops[1].u.imm;
        MCond mc        = br->ops[2].u.cond;
        uint32_t dst_b  = redir_blk(ctx, br->ops[3].u.block_id);
        bool is_u    = (mc == MCOND_CC || mc == MCOND_CS);
        bool want_ne = (mc == MCOND_LT || mc == MCOND_CC);
        fprintf(out, "\t%s $1, %s, %" PRId64 "\n", is_u ? "sltiu" : "slti", rs1, imm);
        fprintf(out, "\t%s $1, $0, %sBB%u_%u\n", want_ne ? "bne" : "beq", lp, mf->fn_index, dst_b);
        if (ds) emit_inst(ctx, mf, ds); else fputs("\tnop\n", out);
        return;
    }
    if (br->op == MI_RV32_BCC && !ctx->need_branch_relax) {
        MCond c = br->ops[0].u.cond;
        const char *rs1 = gp_name(br->ops[1].u.preg);
        const char *rs2 = gp_name(br->ops[2].u.preg);
        uint32_t dst_b  = redir_blk(ctx, br->ops[3].u.block_id);
        if (br->ops[2].u.preg == MIPS_ZERO &&
            (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)) {
            const char *mn = (c == MCOND_LT) ? "bltz" : (c == MCOND_GE) ? "bgez"
                           : (c == MCOND_GT) ? "bgtz" : "blez";
            fprintf(out, "\t%s %s, %sBB%u_%u\n", mn, rs1, lp, mf->fn_index, dst_b);
            if (ds) emit_inst(ctx, mf, ds); else fputs("\tnop\n", out);
            return;
        }
        static const struct { const char *slt; bool swap; bool want_ne; } SLT[16] = {
            [MCOND_LT] = { "slt",  false, true  }, [MCOND_GE] = { "slt",  false, false },
            [MCOND_GT] = { "slt",  true,  true  }, [MCOND_LE] = { "slt",  true,  false },
            [MCOND_CC] = { "sltu", false, true  }, [MCOND_CS] = { "sltu", false, false },
            [MCOND_HI] = { "sltu", true,  true  }, [MCOND_LS] = { "sltu", true,  false }
        };
        unsigned idx = (unsigned)c;
        if (idx < 16u && SLT[idx].slt) {
            fprintf(out, "\t%s $1, %s, %s\n", SLT[idx].slt,
                    SLT[idx].swap ? rs2 : rs1, SLT[idx].swap ? rs1 : rs2);
            fprintf(out, "\t%s $1, $0, %sBB%u_%u\n",
                    SLT[idx].want_ne ? "bne" : "beq", lp, mf->fn_index, dst_b);
        } else {
            fprintf(out, "\t%s %s, %s, %sBB%u_%u\n",
                    (c == MCOND_EQ) ? "beq" : "bne", rs1, rs2, lp, mf->fn_index, dst_b);
        }
        if (ds) emit_inst(ctx, mf, ds); else fputs("\tnop\n", out);
        return;
    }
    if (ds) emit_inst(ctx, mf, ds);
    emit_inst(ctx, mf, br);
}

static bool mips_is_delay_branch(const MipsAsmCtx *ctx, const MInst *ins) {
    if (ins->op == MI_RV32_J || ins->op == MI_RV32_RET) return true;
    if (!ctx->need_branch_relax && (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI)) return true;
    return false;
}

static void mips_branch_reads(const MInst *br, bool is_64, uint64_t *out_rd, bool *out_uses_at) {
    *out_rd = 0u;
    *out_uses_at = false;
    if (br->op == MI_RV32_RET) {
        *out_rd = UINT64_C(1) << 31u; /* $ra */
    } else if (br->op == MI_T2_BCI) {
        *out_rd = mips_preg_bits(br->ops[0].u.preg, 4u, is_64);
        *out_uses_at = true;
    } else if (br->op == MI_RV32_BCC) {
        MCond c = br->ops[0].u.cond;
        MPReg r1 = br->ops[1].u.preg;
        MPReg r2 = br->ops[2].u.preg;
        *out_rd = mips_preg_bits(r1, 4u, is_64) | mips_preg_bits(r2, 4u, is_64);
        bool single_br = (c == MCOND_EQ || c == MCOND_NE ||
                          (r2 == MIPS_ZERO &&
                           (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)));
        *out_uses_at = !single_br;
    }
}

static void mips_emit_blocks_with_ds(MipsAsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                                     const uint32_t *blk_redir, const bool *blk_skip) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    bool is_64 = ctx->is_64;
    uint32_t nb = mf->blocks.len;
    PirDwarfLocState loc_st = { 0u, false };

    uint32_t *next_live = NULL;
    pir_asm_build_next_live(mf, blk_redir, &next_live);

    /* Hoist delay-slot scratch arrays to function scope (1 alloc per function). */
    uint32_t max_len = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (mf->blocks.data[b].insts.len > max_len) max_len = mf->blocks.data[b].insts.len;
    }
    int32_t *ds_for  = max_len ? (int32_t *)malloc((size_t)max_len * sizeof(int32_t)) : NULL;
    uint8_t *used_ds = max_len ? (uint8_t *)malloc((size_t)max_len * sizeof(uint8_t)) : NULL;
    if (max_len && (!ds_for || !used_ds)) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);

        uint32_t nl = next_live ? next_live[b] : nb;
        uint32_t len = blk->insts.len;
        if (len > 0u) {
            const MInst *last = &blk->insts.data[len - 1u];
            if (last->op == MI_RV32_J && last->op_count >= 1u && last->ops[0].kind == MOP_BLOCK) {
                uint32_t tgt = blk_redir ? blk_redir[last->ops[0].u.block_id] : last->ops[0].u.block_id;
                if (tgt == nl) len--;
            }
        }

        for (uint32_t j = 0u; j < len; ++j) {
            ds_for[j]  = -1;
            used_ds[j] = 0u;
        }

        for (uint32_t j = 0u; j < len; ++j) {
            const MInst *br = &blk->insts.data[j];
            if (!mips_is_delay_branch(ctx, br)) continue;
            uint64_t br_rd = 0u;
            bool br_at = false;
            mips_branch_reads(br, is_64, &br_rd, &br_at);

            for (uint32_t dist = 1u; dist <= 2u && j >= dist; ++dist) {
                uint32_t ci = j - dist;
                if (used_ds[ci]) continue;
                const MInst *cand = &blk->insts.data[ci];
                if (!mips_can_fill_delay_slot(cand, is_64)) continue;
                uint64_t crd = 0u, cwr = 0u;
                mips_inst_rw_masks(cand, is_64, &crd, &cwr);
                if ((cwr & br_rd) != 0u) continue;
                if (br_at && (((crd | cwr) & (UINT64_C(1) << 1u)) != 0u)) continue;

                if (dist == 2u) {
                    const MInst *mid = &blk->insts.data[j - 1u];
                    if (mips_is_barrier(mid)) continue;
                    if (mips_is_mem_op(cand, is_64) &&
                        (mips_is_mem_op(mid, is_64) || mid->op == MI_RV32_MOV_SP)) {
                        continue;
                    }
                    if (is_64 && mips_touches_hilo(cand) && mips_touches_hilo(mid)) continue;
                    uint64_t mrd = 0u, mwr = 0u;
                    mips_inst_rw_masks(mid, is_64, &mrd, &mwr);
                    if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) continue;
                    if ((mips_is_mem_op(cand, is_64) && ((mwr & (UINT64_C(1) << 29u)) != 0u)) ||
                        (mips_is_mem_op(mid, is_64)  && ((cwr & (UINT64_C(1) << 29u)) != 0u))) {
                        continue;
                    }
                }
                ds_for[j] = (int32_t)ci;
                used_ds[ci] = 1u;
                break;
            }
        }

        for (uint32_t j = 0u; j < len; ++j) {
            if (used_ds[j]) continue;
            const MInst *ins = &blk->insts.data[j];
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            if (ds_for[j] >= 0) {
                emit_branch_with_ds(ctx, mf, ins, &blk->insts.data[(uint32_t)ds_for[j]]);
            } else {
                emit_inst(ctx, mf, ins);
            }
        }
    }

    free(ds_for);
    free(used_ds);
    free(next_live);
}

static bool mips_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    MipsAsmCtx *ctx = (MipsAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    bool is_64 = ctx->is_64;

    ctx->f64_pool.len = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += mips_max_inst_words(&blk->insts.data[j], is_64);
        }
    }
    ctx->need_branch_relax = (total_words > MIPS_BRANCH_RELAX_WORDS);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_mips_needs_sym_quote);
    fputs("\t.set push\n\t.set noreorder\n\t.set nomacro\n\t.set noat\n", out);
    if (is_64 && (mf->has_vec || target->caps.max_simd_bits >= 128u)) {
        fputs("\t.set mips64r5\n\t.set fp=64\n\t.set msa\n", out);
    }
    mips_emit_blocks_with_ds(ctx, mod, mf, blk_redir, blk_skip);
    fputs("\t.set pop\n", out);
    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_mips_needs_sym_quote);
    if (!is_64) {
        pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->f64_pool, "FC", ".8byte");
        pir_const_pool_free(&ctx->f64_pool);
    }

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static void mips_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target,
                                  bool is_64) {
    MipsAsmCtx *ctx = (MipsAsmCtx *)calloc(1u, sizeof(MipsAsmCtx));
    if (!ctx) abort();
    ctx->is_64 = is_64;
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_mips_needs_sym_quote,
                              mips_emit_function);
    ctx->base.header_prefix = is_64
        ? "\t.set mips64r2\n\t.set nomicromips\n\t.set nomips16\n"
        : "\t.set mips32r2\n\t.set nomicromips\n\t.set nomips16\n";
    ctx->base.header_emit_text_sec = true;
}

void pir_mips32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    mips_asm_emitter_init(em, out, target, false);
}

void pir_mips64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    mips_asm_emitter_init(em, out, target, true);
}

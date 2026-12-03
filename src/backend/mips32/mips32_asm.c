/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 32-bit (MIPS32r2 BE/LE, O32 ABI) GAS/LLVM-MC Assembly Emitter (ELF).
 *
 * Emits strict `.set noreorder` / `.set noat` / `.set nomacro` assembly with
 * explicit branch/jump delay-slot `nop`s, hardware `mul`/`mult`/`multu`/`div`/`divu`,
 * CP1 IEEE-754 FPU (`$f0..$f30` even pairs), and `ll`/`sc` + `sync` atomics.
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

typedef struct {
    PirAsmBaseCtx   base;
    uint32_t        local_seq;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirConstPool    f64_pool;
} Mips32AsmCtx;

static uint32_t redir_blk(const Mips32AsmCtx *ctx, uint32_t bid) {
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

static const char *gp_name(MPReg p) {
    return MIPS_GP_NAMES[mips_reg_num(p) & 31u];
}

static const char *fp_name(MPReg p) {
    return MIPS_FP_NAMES[mips_reg_num(p) & 31u];
}

static void mips32_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, pir_asm_mips_needs_sym_quote);
}

static uint32_t add_f64_const(Mips32AsmCtx *ctx, uint64_t bits) {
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

static void emit_branch_cond(Mips32AsmCtx *ctx, const MFunc *mf, MCond c,
                             const char *rs1, const char *rs2, uint32_t dst_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (strcmp(rs2, "$0") == 0 &&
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

static void emit_mips_bc1(Mips32AsmCtx *ctx, const MFunc *mf, bool on_true, uint32_t dst_blk) {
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

static void emit_mask_subword(FILE *out, const char *dst, const char *src, uint32_t wmask) {
    fprintf(out, "\tandi %s, %s, %u\n", dst, src, (unsigned)wmask);
}

static uint32_t mips32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return 32u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return 28u;
    if (ins->op == MI_RV32_SWITCH_TBL) return 16u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return 14u;
    if (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
        ins->op == MI_RV32_CALL ||
        ins->op == MI_RV32_LI || ins->op == MI_RV32_SYM_ADDR ||
        ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_LOAD_IMM_F64) {
        return 5u;
    }
    return 3u;
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            emit_li32(out, gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\taddu %s, %s, $0\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\taddu %s, $sp, $0\n", gp_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\taddu $sp, %s, $0\n", gp_name(ins->ops[0].u.preg));
            }
            return;

        case MI_RV32_SYM_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            fprintf(out, "\tlui %s, %%hi(", rd);
            mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            fprintf(out, "\taddiu %s, %s, %%lo(", rd, rd);
            mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            if (target->os == PIR_OS_BAREMETAL) {
                fprintf(out, "\tlui %s, %%hi(", rd);
                mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\taddiu %s, %s, %%lo(", rd, rd);
                mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
            } else {
                /* Linux MIPS32 Local-Exec TLS: rdhwr $3, $29 returns TP; add %tprel_hi/%tprel_lo */
                fputs("\t.set push\n\t.set mips32r2\n\trdhwr $1, $29\n\t.set pop\n", out);
                fprintf(out, "\tlui %s, %%tprel_hi(", rd);
                mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\taddiu %s, %s, %%tprel_lo(", rd, rd);
                mips32_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\taddu %s, %s, $1\n", rd, rd);
            }
            return;
        }

        case MI_RV32_LD: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lb" : "lbu")
                           : (ins->width == 2u) ? (ins->is_signed ? "lh" : "lhu") : "lw";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_ST: {
            const char *mn = (ins->width == 1u) ? "sb" : (ins->width == 2u) ? "sh" : "sw";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FLD:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "lwc1" : "ldc1",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "swc1" : "sdc1",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ADD:
            fprintf(out, "\taddu %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SUB:
            fprintf(out, "\tsubu %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_MUL:
            fprintf(out, "\tmul %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_MULH:
            fprintf(out, "\tmult %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_MULHU:
            fprintf(out, "\tmultu %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_DIV:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tdiv $0, %s, %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmflo %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_DIVU:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tdivu $0, %s, %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmflo %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REM:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tdiv $0, %s, %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmfhi %s\n", gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REMU:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tdivu $0, %s, %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            fprintf(out, "\tmfhi %s\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
        case MI_RV32_SLL: case MI_RV32_SRL: case MI_RV32_SRA:
        case MI_RV32_SLT: case MI_RV32_SLTU: {
            const char *mn = (ins->op == MI_RV32_AND)  ? "and"
                           : (ins->op == MI_RV32_OR)   ? "or"
                           : (ins->op == MI_RV32_XOR)  ? "xor"
                           : (ins->op == MI_RV32_SLL)  ? "sllv"
                           : (ins->op == MI_RV32_SRL)  ? "srlv"
                           : (ins->op == MI_RV32_SRA)  ? "srav"
                           : (ins->op == MI_RV32_SLT)  ? "slt" : "sltu";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_ADDI: case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
        case MI_RV32_SLLI: case MI_RV32_SRLI: case MI_RV32_SRAI:
        case MI_RV32_SLTI: case MI_RV32_SLTIU: {
            const char *mn = (ins->op == MI_RV32_ADDI)  ? "addiu"
                           : (ins->op == MI_RV32_ANDI)  ? "andi"
                           : (ins->op == MI_RV32_ORI)   ? "ori"
                           : (ins->op == MI_RV32_XORI)  ? "xori"
                           : (ins->op == MI_RV32_SLLI)  ? "sll"
                           : (ins->op == MI_RV32_SRLI)  ? "srl"
                           : (ins->op == MI_RV32_SRAI)  ? "sra"
                           : (ins->op == MI_RV32_SLTI)  ? "slti" : "sltiu";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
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
            /* Operands pinned to $8/$9/$10 ($t0/$t1/$t2); $1, $24, $25, $14, $15 free as temps. */
            const char *rd  = gp_name(ins->ops[0].u.preg);
            const char *ptr = gp_name(ins->ops[1].u.preg);
            const char *val = gp_name(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            fputs("\tsync\n", out);
            if (ins->width == 4u) {
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tll %s, 0(%s)\n", rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\taddu $24, %s, %s\n", rd, val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubu $24, %s, %s\n", rd, val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor $24, %s, %s\n",   rd, val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\taddu $24, %s, $0\n", val);     break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tsc $24, 0(%s)\n", ptr);
                fprintf(out, "\tbeq $24, $0, %sARM_%u\n\tnop\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                /* $14 = aligned word ptr, $15 = bit shift */
                fprintf(out, "\taddiu $1, $0, -4\n");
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
                emit_mask_subword(out, "$24", "$24", wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", rd);
                fprintf(out, "\tsrlv $24, $24, $15\n");
                emit_mask_subword(out, "$24", "$24", wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", rd);
                fprintf(out, "\tsc $24, 0($14)\n");
                fprintf(out, "\tbeq $24, $0, %sARM_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tsrlv %s, %s, $15\n", rd, rd);
                emit_mask_subword(out, rd, rd, wmask);
            }
            fputs("\tsync\n", out);
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            /* Operands pinned to $8..$12; $1, $14, $15, $24, $25 free as temps. */
            const char *r_old = gp_name(ins->ops[0].u.preg);
            const char *r_ok  = gp_name(ins->ops[1].u.preg);
            const char *ptr   = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_seq++;
            fputs("\tsync\n", out);
            if (ins->width == 4u) {
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tll %s, 0(%s)\n", r_old, ptr);
                fprintf(out, "\tbne %s, %s, %sCASF_%u\n\tnop\n", r_old, exp, lp, seq);
                fprintf(out, "\taddu $24, %s, $0\n", des);
                fprintf(out, "\tsc $24, 0(%s)\n", ptr);
                fprintf(out, "\tbeq $24, $0, %sCAS_%u\n\tnop\n", lp, seq);
                fprintf(out, "\taddiu %s, $0, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\taddu %s, $0, $0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddiu $1, $0, -4\n");
                fprintf(out, "\tand $14, %s, $1\n", ptr);
                fprintf(out, "\tandi $15, %s, 3\n", ptr);
                if (target->is_big_endian) {
                    fprintf(out, "\txori $15, $15, %u\n", (unsigned)(4u - ins->width));
                }
                fprintf(out, "\tsll $15, $15, 3\n");
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tll %s, 0($14)\n", r_old);
                fprintf(out, "\tsrlv $24, %s, $15\n", r_old);
                emit_mask_subword(out, "$24", "$24", wmask);
                emit_mask_subword(out, r_ok, exp, wmask);
                fprintf(out, "\tbne $24, %s, %sCASF_%u\n\tnop\n", r_ok, lp, seq);
                fprintf(out, "\txor $24, $24, %s\n", des);
                emit_mask_subword(out, "$24", "$24", wmask);
                fprintf(out, "\tsllv $24, $24, $15\n");
                fprintf(out, "\txor $24, $24, %s\n", r_old);
                fprintf(out, "\tsc $24, 0($14)\n");
                fprintf(out, "\tbeq $24, $0, %sCAS_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tsrlv %s, %s, $15\n", r_old, r_old);
                emit_mask_subword(out, r_old, r_old, wmask);
                fprintf(out, "\taddiu %s, $0, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\taddu %s, $24, $0\n", r_old);
                fprintf(out, "\taddu %s, $0, $0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            }
            fputs("\tsync\n", out);
            return;
        }

        case MI_RV32_FMV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\t%s %s, %s\n", ins->width == 4u ? "mov.s" : "mov.d",
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\tmtc1 %s, %s\n", gp_name(ins->ops[1].u.preg), fp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\tmfc1 %s, %s\n", gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            const char *fd = fp_name(ins->ops[0].u.preg);
            if (bits == 0u) {
                fprintf(out, "\tmtc1 $0, %s\n\tmthc1 $0, %s\n", fd, fd);
            } else {
                uint32_t cid = add_f64_const(ctx, bits);
                fprintf(out, "\tlui $1, %%hi(%sFC%u_%u)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tldc1 %s, %%lo(%sFC%u_%u)($1)\n", fd, lp, mf->fn_index, cid);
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
                    ins->is_signed ? "mult" : "multu",
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg),
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_EXT:
            if (ins->is_signed && ins->width == 1u) {
                fprintf(out, "\tseb %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            } else if (ins->is_signed && ins->width == 2u) {
                fprintf(out, "\tseh %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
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
                fprintf(out, "\taddu $1, %s, $0\n", gp_name(cond));
                fprintf(out, "\taddu %s, %s, $0\n", gp_name(d), gp_name(fv));
                fprintf(out, "\tmovn %s, %s, $1\n", gp_name(d), gp_name(tv));
            } else {
                fprintf(out, "\taddu %s, %s, $0\n", gp_name(d), gp_name(fv));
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
            fprintf(out, "\taddu %s, $0, $0\n", rd);
            fprintf(out, "\taddiu $1, $0, 1\n");
            fprintf(out, "\t%s %s, $1, $fcc0\n", ((ins->aux_id & 1u) != 0u) ? "movf" : "movt", rd);
            return;
        }

        case MI_T2_BCI: {
            const char *rs1 = gp_name(ins->ops[0].u.preg);
            int64_t imm     = ins->ops[1].u.imm;
            MCond mc        = ins->ops[2].u.cond;
            uint32_t dst_b  = redir_blk(ctx, ins->ops[3].u.block_id);
            bool is_u = (mc == MCOND_CC || mc == MCOND_CS);
            bool want_ne = (mc == MCOND_LT || mc == MCOND_CC);
            fprintf(out, "\t%s $1, %s, %" PRId64 "\n", is_u ? "sltiu" : "slti", rs1, imm);
            emit_branch_cond(ctx, mf, want_ne ? MCOND_NE : MCOND_EQ, "$1", "$0", dst_b);
            return;
        }

        case MI_T2_FBC: {
            const char *fa = fp_name(ins->ops[0].u.preg);
            const char *fb = fp_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            bool unord     = (ins->aux_id != 0u);
            char fc        = (ins->width == 4u) ? 's' : 'd';
            const char *cc = "c.eq";
            bool on_true   = true;
            const char *lhs = fa, *rhs = fb;
            if (mc == MCOND_EQ) {
                cc = unord ? "c.ueq" : "c.eq"; on_true = true;
            } else if (mc == MCOND_NE) {
                cc = unord ? "c.eq" : "c.ueq"; on_true = false;
            } else if (mc == MCOND_LT) {
                if (unord) { cc = "c.ole"; lhs = fb; rhs = fa; on_true = false; }
                else       { cc = "c.olt"; on_true = true; }
            } else if (mc == MCOND_LE) {
                if (unord) { cc = "c.olt"; lhs = fb; rhs = fa; on_true = false; }
                else       { cc = "c.ole"; on_true = true; }
            } else if (mc == MCOND_GT) {
                if (unord) { cc = "c.ole"; on_true = false; }
                else       { cc = "c.olt"; lhs = fb; rhs = fa; on_true = true; }
            } else { /* MCOND_GE */
                if (unord) { cc = "c.olt"; on_true = false; }
                else       { cc = "c.ole"; lhs = fb; rhs = fa; on_true = true; }
            }
            fprintf(out, "\t%s.%c %s, %s\n", cc, fc, lhs, rhs);
            emit_mips_bc1(ctx, mf, on_true, dst_b);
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
            fprintf(out, "\tmtc1 %s, $f18\n", rs);
            fprintf(out, "\tcvt.%c.w %s, $f18\n", ins->width == 4u ? 's' : 'd', fd);
            return;
        }

        case MI_RV32_FCVT_F_WU: {
            /* Unsigned u32 -> f64 (or f32 via exact f64): cvt.d.w + (if rs<0: add 2^32). */
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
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
            return;
        }

        case MI_RV32_FCVT_W_F: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            fprintf(out, "\ttrunc.w.%c $f18, %s\n", ins->width == 4u ? 's' : 'd', fs);
            fprintf(out, "\tmfc1 %s, $f18\n", rd);
            return;
        }

        case MI_RV32_FCVT_WU_F: {
            /* Raw f32/f64 -> u32 in [0, 2^32): if x >= 2^31, (trunc(x - 2^31) ^ 0x80000000). */
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            uint32_t seq = ctx->local_seq++;
            uint32_t cid = add_f64_const(ctx, UINT64_C(0x41E0000000000000)); /* 2147483648.0 */
            if (ins->width == 4u) {
                fprintf(out, "\tcvt.d.s $f18, %s\n", fs);
            } else {
                fprintf(out, "\tmov.d $f18, %s\n", fs);
            }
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
            return;
        }

        case MI_RV32_J:
            fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC:
            emit_branch_cond(ctx, mf, ins->ops[0].u.cond,
                             gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg),
                             redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_RV32_CALL: {
            const char *cname = ins->ops[0].u.sym.name;
            if ((!pir_asm_mips_needs_sym_quote(cname) && pir_asm_is_bare_ident(cname, false, false))) {
                fprintf(out, "\tjal %s\n\tnop\n", cname);
            } else {
                fputs("\tlui $25, %hi(", out);
                mips32_emit_sym(out, target, cname);
                fputs(")\n\taddiu $25, $25, %lo(", out);
                mips32_emit_sym(out, target, cname);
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
                emit_branch_cond(ctx, mf, MCOND_CS, "$24", "$25", def_b);
                fprintf(out, "\tsll $24, $24, 2\n");
            }
            fprintf(out, "\tlui $25, %%hi(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddiu $25, $25, %%lo(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddu $24, $25, $24\n");
            fprintf(out, "\tlw $1, 0($24)\n");
            fprintf(out, "\taddu $1, $25, $1\n");
            fprintf(out, "\tjr $1\n\tnop\n");
            return;
        }

        case MI_RV32_RET:
            fputs("\tjr $ra\n\tnop\n", out);
            return;

        case MI_RV32_UNIMP:
            fputs("\tbreak\n", out);
            return;

        default:
            pir_asm_unexpected_op("mips32", ins->op);
    }
}

static uint64_t mips32_asm_preg_bit(MPReg p) {
    if (mips_is_fp_preg(p)) return UINT64_C(1) << (32u + (mips_reg_num(p) & 31u));
    uint32_t r = mips_reg_num(p) & 31u;
    return (r == 0u) ? 0u : (UINT64_C(1) << r);
}

static void mips32_asm_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint64_t bit = mips32_asm_preg_bit(ins->ops[k].u.preg);
            if (ins->ops[k].is_use) rd |= bit;
            if (ins->ops[k].is_def) wr |= bit;
        }
    }
    if (ins->op == MI_RV32_MOV_SP) {
        if (ins->aux_id == 0u) rd |= (UINT64_C(1) << 29u);
        else                   wr |= (UINT64_C(1) << 29u);
    }
    if (ins->op == MI_T2_SELECT || ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI ||
        ins->op == MI_RV32_FEQ || ins->op == MI_RV32_FLT || ins->op == MI_RV32_FLE ||
        ins->op == MI_RV32_LOAD_IMM_F64 || ins->op == MI_RV32_TLS_ADDR) {
        wr |= (UINT64_C(1) << 1u);
    }
    if (ins->op == MI_RV32_FCVT_F_W || ins->op == MI_RV32_FCVT_W_F) {
        wr |= (UINT64_C(3) << (32u + 18u)); /* $f18/$f19 scratch pair */
    } else if (ins->op == MI_RV32_FCVT_F_WU) {
        wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(1) << 1u);
    } else if (ins->op == MI_RV32_FCVT_WU_F) {
        wr |= (UINT64_C(3) << (32u + 18u)) | (UINT64_C(3) << (32u + 16u)) | (UINT64_C(1) << 1u);
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool mips32_is_mem_op(const MInst *ins) {
    return ins->op == MI_RV32_LD || ins->op == MI_RV32_ST ||
           ins->op == MI_RV32_FLD || ins->op == MI_RV32_FST;
}

static bool mips32_can_fill_delay_slot(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_RV32_MV:
            return ins->op_count >= 2u && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_RV32_LI: {
            uint32_t u = (uint32_t)ins->ops[1].u.imm;
            int32_t  s = (int32_t)u;
            return u == 0u || (s >= -32768 && s <= 32767) || u <= 0xFFFFu || (u & 0xFFFFu) == 0u;
        }
        case MI_RV32_ADD:   case MI_RV32_SUB:   case MI_RV32_MUL:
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
        default:
            return false;
    }
}

static void emit_branch_with_ds(Mips32AsmCtx *ctx, const MFunc *mf, const MInst *br,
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
        if (strcmp(rs2, "$0") == 0 &&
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

static bool mips32_is_delay_branch(const Mips32AsmCtx *ctx, const MInst *ins) {
    if (ins->op == MI_RV32_J || ins->op == MI_RV32_RET) return true;
    if (!ctx->need_branch_relax && (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI)) return true;
    return false;
}

/* Any control-flow or synchronization instruction that a dist==2 delay-slot
 * candidate must NEVER be hoisted across (regardless of need_branch_relax). */
static bool mips32_is_ctrl_or_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_RV32_J:
        case MI_RV32_BCC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_RV32_RET:
        case MI_RV32_CALL:
        case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL:
        case MI_RV32_FENCE:
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
        case MI_RV32_UNIMP:
            return true;
        default:
            return false;
    }
}

static void mips32_branch_reads(const MInst *br, uint64_t *out_rd, bool *out_uses_at) {
    *out_rd = 0u;
    *out_uses_at = false;
    if (br->op == MI_RV32_RET) {
        *out_rd = UINT64_C(1) << 31u; /* $ra */
    } else if (br->op == MI_T2_BCI) {
        *out_rd = mips32_asm_preg_bit(br->ops[0].u.preg);
        *out_uses_at = true;
    } else if (br->op == MI_RV32_BCC) {
        MCond c = br->ops[0].u.cond;
        MPReg r1 = br->ops[1].u.preg;
        MPReg r2 = br->ops[2].u.preg;
        *out_rd = mips32_asm_preg_bit(r1) | mips32_asm_preg_bit(r2);
        bool single_br = (c == MCOND_EQ || c == MCOND_NE ||
                          (r2 == MIPS_ZERO &&
                           (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)));
        *out_uses_at = !single_br;
    }
}

static void mips32_emit_blocks_with_ds(Mips32AsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                                       const uint32_t *blk_redir, const bool *blk_skip) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;
    PirDwarfLocState loc_st = { 0u, false };

    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        uint32_t len = blk->insts.len;
        /* Drop trailing fallthrough MI_RV32_J to next_live. */
        if (len > 0u) {
            const MInst *last = &blk->insts.data[len - 1u];
            if (last->op == MI_RV32_J && last->op_count >= 1u && last->ops[0].kind == MOP_BLOCK) {
                uint32_t tgt = blk_redir ? blk_redir[last->ops[0].u.block_id] : last->ops[0].u.block_id;
                if (tgt == next_live) len--;
            }
        }

        /* Select at most one delay-slot filler for each delay-slot branch in this block. */
        int32_t *ds_for = (len > 0u) ? (int32_t *)malloc((size_t)len * sizeof(int32_t)) : NULL;
        uint8_t *used_ds = (len > 0u) ? (uint8_t *)calloc((size_t)len, sizeof(uint8_t)) : NULL;
        if (len > 0u && (!ds_for || !used_ds)) abort();
        for (uint32_t j = 0u; j < len; ++j) ds_for[j] = -1;

        for (uint32_t j = 0u; j < len; ++j) {
            const MInst *br = &blk->insts.data[j];
            if (!mips32_is_delay_branch(ctx, br)) continue;
            uint64_t br_rd = 0u;
            bool br_at = false;
            mips32_branch_reads(br, &br_rd, &br_at);

            /* Check j-1 first, then j-2 (if independent of j-1). */
            for (uint32_t dist = 1u; dist <= 2u && j >= dist; ++dist) {
                uint32_t ci = j - dist;
                if (used_ds[ci]) continue;
                const MInst *cand = &blk->insts.data[ci];
                if (!mips32_can_fill_delay_slot(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                mips32_asm_rw_masks(cand, &crd, &cwr);
                if ((cwr & br_rd) != 0u) continue;
                if (br_at && (((crd | cwr) & (UINT64_C(1) << 1u)) != 0u)) continue;

                if (dist == 2u) {
                    const MInst *mid = &blk->insts.data[j - 1u];
                    if (mips32_is_ctrl_or_barrier(mid)) {
                        continue;
                    }
                    if (mips32_is_mem_op(cand) && (mips32_is_mem_op(mid) || mid->op == MI_RV32_MOV_SP)) {
                        continue;
                    }
                    uint64_t mrd = 0u, mwr = 0u;
                    mips32_asm_rw_masks(mid, &mrd, &mwr);
                    if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) continue;
                    /* Do not move a load/store across $sp update! */
                    if ((mips32_is_mem_op(cand) && ((mwr & (UINT64_C(1) << 29u)) != 0u)) ||
                        (mips32_is_mem_op(mid)  && ((cwr & (UINT64_C(1) << 29u)) != 0u))) {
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

        free(ds_for);
        free(used_ds);
    }
}

static bool mips32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    ctx->f64_pool.len = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += mips32_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 24000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_mips_needs_sym_quote);
    fputs("\t.set push\n\t.set noreorder\n\t.set nomacro\n\t.set noat\n", out);
    mips32_emit_blocks_with_ds(ctx, mod, mf, blk_redir, blk_skip);
    fputs("\t.set pop\n", out);
    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_mips_needs_sym_quote);
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->f64_pool, "FC", ".8byte");
    pir_const_pool_free(&ctx->f64_pool);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_mips32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)calloc(1u, sizeof(Mips32AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_mips_needs_sym_quote, mips32_emit_function);
    ctx->base.header_prefix        = "\t.set mips32r2\n\t.set nomicromips\n\t.set nomips16\n";
    ctx->base.header_emit_text_sec = true;
}

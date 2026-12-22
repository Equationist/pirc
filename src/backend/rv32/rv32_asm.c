/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 32-bit (RV32IMAFD) GAS/LLVM-MC Assembly Emitter (ELF).
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "backend/rv32/rv32_internal.h"

typedef struct {
    PirAsmBaseCtx   base;
    uint32_t        local_seq;
    const uint32_t *blk_redir;
    const uint64_t *blk_est_word;
    const uint64_t *blk_term_word;
    uint32_t        nblocks;
    uint32_t        cur_blk;
    bool            need_branch_relax;
    PirConstPool    f64_pool;
} Rv32AsmCtx;

static uint32_t redir_blk(const Rv32AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static const char *RV32_GP_NAMES[32] = {
    "zero", "ra", "sp",  "gp",  "tp", "t0", "t1", "t2",
    "s0",   "s1", "a0",  "a1",  "a2", "a3", "a4", "a5",
    "a6",   "a7", "s2",  "s3",  "s4", "s5", "s6", "s7",
    "s8",   "s9", "s10", "s11", "t3", "t4", "t5", "t6"
};

static const char *RV32_FP_NAMES[32] = {
    "ft0", "ft1", "ft2",  "ft3",  "ft4", "ft5", "ft6",  "ft7",
    "fs0", "fs1", "fa0",  "fa1",  "fa2", "fa3", "fa4",  "fa5",
    "fa6", "fa7", "fs2",  "fs3",  "fs4", "fs5", "fs6",  "fs7",
    "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"
};

static const char *gp_name(MPReg p) {
    return RV32_GP_NAMES[rv32_reg_num(p) & 31u];
}

static const char *fp_name(MPReg p) {
    return RV32_FP_NAMES[rv32_reg_num(p) & 31u];
}

static void rv32_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, pir_asm_rv_needs_sym_quote);
}

static uint32_t add_f64_const(Rv32AsmCtx *ctx, uint64_t bits) {
    return pir_const_pool_add(&ctx->f64_pool, bits, 8u);
}

static void emit_bcc(Rv32AsmCtx *ctx, const MFunc *mf, MCond c,
                     const char *rs1, const char *rs2, uint32_t dst_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    bool swap = false;
    if (rv32_branch_needs_relax(ctx->need_branch_relax, ctx->blk_est_word, ctx->blk_term_word,
                                ctx->cur_blk, dst_blk, ctx->nblocks)) {
        const char *inv = pir_asm_rv_bcc_mnem(pir_asm_invert_cond(c), &swap);
        const char *a = swap ? rs2 : rs1;
        const char *b = swap ? rs1 : rs2;
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %s, %s, %sBRX%u\n", inv, a, b, lp, seq);
        fprintf(out, "\tj %sBB%u_%u\n", lp, mf->fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        const char *mn = pir_asm_rv_bcc_mnem(c, &swap);
        const char *a = swap ? rs2 : rs1;
        const char *b = swap ? rs1 : rs2;
        fprintf(out, "\t%s %s, %s, %sBB%u_%u\n", mn, a, b, lp, mf->fn_index, dst_blk);
    }
}

static void emit_mask_subword(FILE *out, const char *dst, const char *src, uint32_t wmask) {
    if (wmask == 0xFFu) {
        fprintf(out, "\tandi %s, %s, 255\n", dst, src);
    } else {
        fprintf(out, "\tslli %s, %s, 16\n\tsrli %s, %s, 16\n", dst, src, dst, dst);
    }
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Rv32AsmCtx *ctx = (Rv32AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    bool is_rv32e = (target->arch == PIR_ARCH_RV32EC);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
            if (ins->op_count == 5u) {
                if (ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    return;
                }
                bool swap = false;
                const char *inv = pir_asm_rv_bcc_mnem(pir_asm_invert_cond(ins->ops[4].u.cond), &swap);
                const char *lhs = gp_name(ins->ops[2].u.preg);
                const char *rhs = gp_name(ins->ops[3].u.preg);
                const char *a = swap ? rhs : lhs;
                const char *b = swap ? lhs : rhs;
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\t%s %s, %s, %sCMOV%u\n", inv, a, b, lp, seq);
                if (ins->ops[1].kind == MOP_IMM) {
                    fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
                } else {
                    fprintf(out, "\tmv %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
                fprintf(out, "%sCMOV%u:\n", lp, seq);
                return;
            }
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmv %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmv %s, sp\n", gp_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmv sp, %s\n", gp_name(ins->ops[0].u.preg));
            }
            return;

        case MI_RV32_SYM_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *op = (ins->ops[1].u.sym.use_got && pir_os_is_elf_unix(target->os)) ? "la" : "lla";
            fprintf(out, "\t%s %s, ", op, rd);
            rv32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputc('\n', out);
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            fprintf(out, "\tlui %s, %%tprel_hi(", rd);
            rv32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            fprintf(out, "\tadd %s, %s, tp, %%tprel_add(", rd, rd);
            rv32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            fprintf(out, "\taddi %s, %s, %%tprel_lo(", rd, rd);
            rv32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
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
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "flw" : "fld",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "fsw" : "fsd",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ADD:   case MI_RV32_SUB:
        case MI_RV32_MUL:   case MI_RV32_MULH:  case MI_RV32_MULHU:
        case MI_RV32_DIV:   case MI_RV32_DIVU:  case MI_RV32_REM:   case MI_RV32_REMU:
        case MI_RV32_AND:   case MI_RV32_OR:    case MI_RV32_XOR:
        case MI_RV32_SLL:   case MI_RV32_SRL:   case MI_RV32_SRA:
        case MI_RV32_SLT:   case MI_RV32_SLTU: {
            const char *mn = (ins->op == MI_RV32_ADD)   ? "add"
                           : (ins->op == MI_RV32_SUB)   ? "sub"
                           : (ins->op == MI_RV32_MUL)   ? "mul"
                           : (ins->op == MI_RV32_MULH)  ? "mulh"
                           : (ins->op == MI_RV32_MULHU) ? "mulhu"
                           : (ins->op == MI_RV32_DIV)   ? "div"
                           : (ins->op == MI_RV32_DIVU)  ? "divu"
                           : (ins->op == MI_RV32_REM)   ? "rem"
                           : (ins->op == MI_RV32_REMU)  ? "remu"
                           : (ins->op == MI_RV32_AND)   ? "and"
                           : (ins->op == MI_RV32_OR)    ? "or"
                           : (ins->op == MI_RV32_XOR)   ? "xor"
                           : (ins->op == MI_RV32_SLL)   ? "sll"
                           : (ins->op == MI_RV32_SRL)   ? "srl"
                           : (ins->op == MI_RV32_SRA)   ? "sra"
                           : (ins->op == MI_RV32_SLT)   ? "slt" : "sltu";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_ADDI: case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
        case MI_RV32_SLLI: case MI_RV32_SRLI: case MI_RV32_SRAI:
        case MI_RV32_SLTI: case MI_RV32_SLTIU: {
            const char *mn = (ins->op == MI_RV32_ADDI)  ? "addi"
                           : (ins->op == MI_RV32_ANDI)  ? "andi"
                           : (ins->op == MI_RV32_ORI)   ? "ori"
                           : (ins->op == MI_RV32_XORI)  ? "xori"
                           : (ins->op == MI_RV32_SLLI)  ? "slli"
                           : (ins->op == MI_RV32_SRLI)  ? "srli"
                           : (ins->op == MI_RV32_SRAI)  ? "srai"
                           : (ins->op == MI_RV32_SLTI)  ? "slti" : "sltiu";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_RV32_SEQZ:
            fprintf(out, "\tseqz %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_SNEZ:
            fprintf(out, "\tsnez %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FENCE:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_ACQUIRE: fputs("\tfence r, rw\n", out); break;
                case PIR_ORDER_RELEASE: fputs("\tfence rw, w\n", out); break;
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED: break;
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST: fputs("\tfence rw, rw\n", out); break;
            }
            return;

        case MI_RV32_ATOMIC_RMW: {
            const char *rd  = gp_name(ins->ops[0].u.preg);
            const char *ptr = gp_name(ins->ops[1].u.preg);
            const char *val = gp_name(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (is_rv32e) {
                const char *ldm = (ins->width == 1u) ? "lbu" : (ins->width == 2u) ? "lhu" : "lw";
                const char *stm = (ins->width == 1u) ? "sb"  : (ins->width == 2u) ? "sh"  : "sw";
                fputs("\tcsrrci t1, mstatus, 8\n", out);
                fprintf(out, "\t%s %s, 0(%s)\n", ldm, rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd t2, %s, %s\n", rd, val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub t2, %s, %s\n", rd, val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand t2, %s, %s\n", rd, val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor t2, %s, %s\n",  rd, val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor t2, %s, %s\n", rd, val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmv t2, %s\n", val);          break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\t%s t2, 0(%s)\n", stm, ptr);
                fputs("\tcsrw mstatus, t1\n", out);
                return;
            }
            if (ins->width == 4u) {
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (%s)\n", rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd t5, %s, %s\n", rd, val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub t5, %s, %s\n", rd, val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand t5, %s, %s\n", rd, val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor t5, %s, %s\n",  rd, val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor t5, %s, %s\n", rd, val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmv t5, %s\n", val);          break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tsc.w.aqrl t6, t5, (%s)\n", ptr);
                fprintf(out, "\tbnez t6, %sARM_%u\n", lp, seq);
            } else {
                /* Sub-word (1B/2B) atomic RMW via aligned-word LR/SC loop. */
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\tandi t5, %s, -4\n", ptr);
                fprintf(out, "\tandi t6, %s, 3\n", ptr);
                fprintf(out, "\tslli t6, t6, 3\n");
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (t5)\n", rd);
                /* Extract old lane in rd (shifted down), compute new lane in t4, insert back. */
                fprintf(out, "\tsrl t4, %s, t6\n", rd);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd t4, t4, %s\n", val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub t4, t4, %s\n", val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand t4, t4, %s\n", val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor t4, t4, %s\n",  val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor t4, t4, %s\n", val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmv t4, %s\n", val);      break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit_mask_subword(out, "t4", "t4", wmask);
                fprintf(out, "\tsll t4, t4, t6\n");
                /* Clear lane bits in word using stack-free sequence: (t4 >> t6) & wmask << t6 */
                fprintf(out, "\txor t4, t4, %s\n", rd);
                fprintf(out, "\tsrl t4, t4, t6\n");
                emit_mask_subword(out, "t4", "t4", wmask);
                fprintf(out, "\tsll t4, t4, t6\n");
                fprintf(out, "\txor t4, t4, %s\n", rd);
                fprintf(out, "\tsc.w.aqrl t4, t4, (t5)\n");
                fprintf(out, "\tbnez t4, %sARM_%u\n", lp, seq);
                fprintf(out, "\tsrl %s, %s, t6\n", rd, rd);
                emit_mask_subword(out, rd, rd, wmask);
            }
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            const char *r_old = gp_name(ins->ops[0].u.preg);
            const char *r_ok  = gp_name(ins->ops[1].u.preg);
            const char *ptr   = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_seq++;
            if (is_rv32e) {
                const char *ldm = (ins->width == 1u) ? "lbu" : (ins->width == 2u) ? "lhu" : "lw";
                const char *stm = (ins->width == 1u) ? "sb"  : (ins->width == 2u) ? "sh"  : "sw";
                const char *cmp_r = exp;
                fputs("\tcsrrci t1, mstatus, 8\n", out);
                fprintf(out, "\t%s %s, 0(%s)\n", ldm, r_old, ptr);
                if (ins->width < 4u) {
                    emit_mask_subword(out, "t2", exp, (ins->width == 1u) ? 0xFFu : 0xFFFFu);
                    cmp_r = "t2";
                }
                fprintf(out, "\tli %s, 0\n", r_ok);
                fprintf(out, "\tbne %s, %s, %sCASD_%u\n", r_old, cmp_r, lp, seq);
                fprintf(out, "\t%s %s, 0(%s)\n", stm, des, ptr);
                fprintf(out, "\tli %s, 1\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
                fputs("\tcsrw mstatus, t1\n", out);
                return;
            }
            if (ins->width == 4u) {
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (%s)\n", r_old, ptr);
                fprintf(out, "\tbne %s, %s, %sCASF_%u\n", r_old, exp, lp, seq);
                fprintf(out, "\tsc.w.aqrl t5, %s, (%s)\n", des, ptr);
                fprintf(out, "\tbnez t5, %sCAS_%u\n", lp, seq);
                fprintf(out, "\tli %s, 1\n", r_ok);
                fprintf(out, "\tj %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tli %s, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\tandi t5, %s, -4\n", ptr);
                fprintf(out, "\tandi t6, %s, 3\n", ptr);
                fprintf(out, "\tslli t6, t6, 3\n");
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (t5)\n", r_old);
                fprintf(out, "\tsrl t4, %s, t6\n", r_old);
                emit_mask_subword(out, "t4", "t4", wmask);
                emit_mask_subword(out, r_ok, exp, wmask);
                fprintf(out, "\tbne t4, %s, %sCASF_%u\n", r_ok, lp, seq);
                fprintf(out, "\txor t4, t4, %s\n", des);
                emit_mask_subword(out, "t4", "t4", wmask);
                fprintf(out, "\tsll t4, t4, t6\n");
                fprintf(out, "\txor t4, t4, %s\n", r_old);
                fprintf(out, "\tsc.w.aqrl t4, t4, (t5)\n");
                fprintf(out, "\tbnez t4, %sCAS_%u\n", lp, seq);
                fprintf(out, "\tsrl %s, %s, t6\n", r_old, r_old);
                emit_mask_subword(out, r_old, r_old, wmask);
                fprintf(out, "\tli %s, 1\n", r_ok);
                fprintf(out, "\tj %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tmv %s, t4\n", r_old);
                fprintf(out, "\tli %s, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_FMV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\t%s %s, %s\n", ins->width == 4u ? "fmv.s" : "fmv.d",
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\tfmv.w.x %s, %s\n", fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\tfmv.x.w %s, %s\n", gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            const char *fd = fp_name(ins->ops[0].u.preg);
            if (bits == 0u) {
                fprintf(out, "\tfcvt.d.w %s, zero\n", fd);
            } else {
                uint32_t cid = add_f64_const(ctx, bits);
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "%sFHI_%u:\n", lp, seq);
                fprintf(out, "\tauipc t5, %%pcrel_hi(%sFC%u_%u)\n", lp, mf->fn_index, cid);
                fprintf(out, "\tfld %s, %%pcrel_lo(%sFHI_%u)(t5)\n", fd, lp, seq);
            }
            return;
        }

        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL: case MI_RV32_FDIV: {
            if (ins->op == MI_RV32_FADD && ins->op_count == 4u) {
                const char *fmn = (ins->aux_id == 2u) ? "fmsub"
                                : (ins->aux_id == 3u) ? "fnmsub"
                                : (ins->aux_id == 4u) ? "fnmadd" : "fmadd";
                fprintf(out, "\t%s.%c %s, %s, %s, %s\n", fmn, ins->width == 4u ? 's' : 'd',
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg),
                        fp_name(ins->ops[2].u.preg), fp_name(ins->ops[3].u.preg));
                return;
            }
            const char *mn = (ins->op == MI_RV32_FADD) ? "fadd"
                           : (ins->op == MI_RV32_FSUB) ? "fsub"
                           : (ins->op == MI_RV32_FMUL) ? "fmul" : "fdiv";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_FNEG: case MI_RV32_FABS: case MI_RV32_FSQRT: {
            const char *mn = (ins->op == MI_RV32_FNEG) ? "fneg"
                           : (ins->op == MI_RV32_FABS) ? "fabs" : "fsqrt";
            fprintf(out, "\t%s.%c %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            const char *mn = (ins->op == MI_RV32_FEQ) ? "feq"
                           : (ins->op == MI_RV32_FLT) ? "flt" : "fle";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_FCVT_S_D:
            fprintf(out, "\tfcvt.s.d %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_D_S:
            fprintf(out, "\tfcvt.d.s %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_F_W:
            fprintf(out, "\tfcvt.%c.w %s, %s\n", ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_F_WU:
            fprintf(out, "\tfcvt.%c.wu %s, %s\n", ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_W_F:
            fprintf(out, "\tfcvt.w.%c %s, %s, rtz\n", ins->width == 4u ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_WU_F:
            fprintf(out, "\tfcvt.wu.%c %s, %s, rtz\n", ins->width == 4u ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_J:
            fprintf(out, "\tj %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC:
            emit_bcc(ctx, mf, ins->ops[0].u.cond,
                     gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg),
                     redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_RV32_CALL: {
            const char *cname = ins->ops[0].u.sym.name;
            if (!pir_asm_rv_needs_sym_quote(cname) && pir_asm_is_bare_ident(cname, true, true)) {
                fprintf(out, "\tcall %s\n", cname);
            } else {
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "%sC%u_%u:\n", lp, mf->fn_index, seq);
                if (pir_os_is_elf_unix(target->os)) {
                    fputs("\tauipc ra, %got_pcrel_hi(", out);
                    rv32_emit_sym(out, target, cname);
                    fputs(")\n", out);
                    fprintf(out, "\tlw ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                    fputs("\tjalr ra, 0(ra)\n", out);
                } else {
                    fputs("\tauipc ra, %pcrel_hi(", out);
                    rv32_emit_sym(out, target, cname);
                    fputs(")\n", out);
                    fprintf(out, "\tjalr ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                }
            }
            return;
        }

        case MI_RV32_CALL_IND:
            fprintf(out, "\tjalr ra, 0(%s)\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            const char *rv = gp_name(ins->ops[0].u.preg);
            const char *tmp1 = is_rv32e ? "t1" : "t5";
            const char *tmp2 = is_rv32e ? "t2" : "t6";
            const char *idx_r = rv;
            if (jt->min_val != 0) {
                idx_r = tmp1;
                if (jt->min_val >= -2047 && jt->min_val <= 2048) {
                    fprintf(out, "\taddi %s, %s, %" PRId64 "\n", tmp1, rv, -jt->min_val);
                } else {
                    fprintf(out, "\tli %s, %" PRId64 "\n", tmp2, jt->min_val);
                    fprintf(out, "\tsub %s, %s, %s\n", tmp1, rv, tmp2);
                }
            }
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
                fprintf(out, "\tli %s, %u\n", tmp2, jt->num_entries);
                emit_bcc(ctx, mf, MCOND_CS, idx_r, tmp2, def_b);
            }
            fprintf(out, "\tlla %s, %sJT%u_%u\n", tmp2, lp, mf->fn_index, jt_id);
            fprintf(out, "\tslli %s, %s, 2\n", tmp1, idx_r);
            fprintf(out, "\tadd %s, %s, %s\n", tmp1, tmp2, tmp1);
            fprintf(out, "\tlw %s, 0(%s)\n", tmp1, tmp1);
            fprintf(out, "\tadd %s, %s, %s\n", tmp1, tmp2, tmp1);
            fprintf(out, "\tjr %s\n", tmp1);
            return;
        }

        case MI_RV32_RET:
            fputs("\tret\n", out);
            return;

        case MI_RV32_UNIMP:
            fputs((target && target->caps.has_rvc) ? "\tc.unimp\n" : "\tunimp\n", out);
            return;

        default:
            pir_asm_unexpected_op("rv32", ins->op);
    }
}

static bool rv32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Rv32AsmCtx *ctx = (Rv32AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    ctx->f64_pool.len = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint64_t *blk_est_word  = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    uint64_t *blk_term_word = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_est_word || !blk_term_word) abort();
    rv32_build_blk_est_words(mf, blk_redir, blk_skip, blk_est_word, blk_term_word);
    ctx->blk_est_word      = blk_est_word;
    ctx->blk_term_word     = blk_term_word;
    ctx->nblocks           = mf->blocks.len;
    ctx->cur_blk           = 0u;
    ctx->need_branch_relax = false;

    uint32_t align_p2 = (target && target->caps.has_rvc) ? 1u : 2u;
    pir_asm_emit_func_prologue(out, mod, target, mf, align_p2, "@", pir_asm_rv_needs_sym_quote);
    pir_asm_emit_blocks_tracked(out, mod, target, mf, blk_redir, blk_skip, MI_RV32_J, true,
                                emit_inst, ctx, &ctx->cur_blk);
    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_rv_needs_sym_quote);
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->f64_pool, "FC", ".quad");
    pir_const_pool_free(&ctx->f64_pool);

    ctx->blk_redir     = NULL;
    ctx->blk_est_word  = NULL;
    ctx->blk_term_word = NULL;
    free(blk_est_word);
    free(blk_term_word);
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_rv32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Rv32AsmCtx *ctx = (Rv32AsmCtx *)calloc(1u, sizeof(Rv32AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_rv_needs_sym_quote, rv32_emit_function);
    ctx->base.header_emit_text_sec = true;
    if (target && target->arch == PIR_ARCH_RV32EC) {
        ctx->base.header_prefix = "\t.attribute arch, \"rv32ec\"\n\t.option rvc\n\t.option norelax\n";
    } else if (target && target->arch == PIR_ARCH_RV32 && target->rv32_isa == PIR_RV32_ISA_IMAC) {
        ctx->base.header_prefix = "\t.attribute arch, \"rv32imac\"\n\t.option rvc\n\t.option norelax\n";
    } else if (target && target->arch == PIR_ARCH_RV32 && target->rv32_isa == PIR_RV32_ISA_IMAFC) {
        ctx->base.header_prefix = "\t.attribute arch, \"rv32imafc\"\n\t.option rvc\n\t.option norelax\n";
    }
}

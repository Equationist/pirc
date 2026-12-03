/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) ELF Assembly Emitter.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx    base;
    const PirModule *mod;
    const uint32_t  *blk_redir;
    bool             need_branch_relax;
    uint32_t         local_lbl_seq;
} Rv64AsmCtx;

static const char *gp_name(MPReg r) {
    static const char *const N[32] = {
        "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2",
        "s0", "s1", "a0", "a1", "a2", "a3", "a4", "a5",
        "a6", "a7", "s2", "s3", "s4", "s5", "s6", "s7",
        "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"
    };
    return N[rv32_reg_num(r) & 31u];
}

static const char *fp_name(MPReg r) {
    static const char *const N[32] = {
        "ft0", "ft1", "ft2", "ft3", "ft4", "ft5", "ft6", "ft7",
        "fs0", "fs1", "fa0", "fa1", "fa2", "fa3", "fa4", "fa5",
        "fa6", "fa7", "fs2", "fs3", "fs4", "fs5", "fs6", "fs7",
        "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"
    };
    return N[rv32_reg_num(r) & 31u];
}

static uint32_t redir_blk(const Rv64AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmv %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_RV32_SYM_ADDR: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            int64_t off = ins->ops[1].u.sym.offset;
            if (pir_os_is_elf_unix(target->os)) {
                fputs("\tla ", out); fputs(d, out); fputs(", ", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
                fputc('\n', out);
                if (off != 0) {
                    if (off >= -2048 && off <= 2047) {
                        fprintf(out, "\taddi %s, %s, %" PRId64 "\n", d, d, off);
                    } else {
                        const char *sc = gp_name((dr == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1);
                        fprintf(out, "\tli %s, %" PRId64 "\n", sc, off);
                        fprintf(out, "\tadd %s, %s, %s\n", d, d, sc);
                    }
                }
            } else {
                fputs("\tlla ", out); fputs(d, out); fputs(", ", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
                if (off > 0) fprintf(out, "+%" PRId64, off);
                else if (off < 0) fprintf(out, "%" PRId64, off);
                fputc('\n', out);
            }
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *d = gp_name(ins->ops[0].u.preg);
            fputs("\tlui ", out); fputs(d, out); fputs(", %tprel_hi(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n\tadd ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
            fputs(", tp, %tprel_add(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n\taddi ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
            fputs(", %tprel_lo(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n", out);
            return;
        }

        case MI_RV32_LD: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lb" : "lbu")
                           : (ins->width == 2u) ? (ins->is_signed ? "lh" : "lhu")
                           : (ins->width == 4u) ? (ins->is_signed ? "lw" : "lwu")
                                                : "ld";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_ST: {
            const char *mn = (ins->width == 1u) ? "sb"
                           : (ins->width == 2u) ? "sh"
                           : (ins->width == 4u) ? "sw" : "sd";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn,
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FLD:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", (ins->width == 4u) ? "flw" : "fld",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", (ins->width == 4u) ? "fsw" : "fsd",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ADD:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "addw" : "add",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_ADDI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "addiw" : "addi",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_SUB:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "subw" : "sub",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MUL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "mulw" : "mul",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MULH:
            fprintf(out, "\tmulh %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MULHU:
            fprintf(out, "\tmulhu %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIV:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "divw" : "div",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIVU:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "divuw" : "divu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REM:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "remw" : "rem",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REMU:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "remuw" : "remu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_AND:
            fprintf(out, "\tand %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ANDI:
            fprintf(out, "\tandi %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_OR:
            fprintf(out, "\tor %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ORI:
            fprintf(out, "\tori %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_XOR:
            fprintf(out, "\txor %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_XORI:
            fprintf(out, "\txori %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_SLL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "sllw" : "sll",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLLI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "slliw" : "slli",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SRL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "srlw" : "srl",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SRLI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "srliw" : "srli",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SRA:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "sraw" : "sra",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SRAI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "sraiw" : "srai",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_SLT:
            fprintf(out, "\tslt %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLTI:
            fprintf(out, "\tslti %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SLTU:
            fprintf(out, "\tsltu %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLTIU:
            fprintf(out, "\tsltiu %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SEQZ:
            fprintf(out, "\tseqz %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        case MI_RV32_SNEZ:
            fprintf(out, "\tsnez %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.s" : "fmv.d",
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.w.x" : "fmv.d.x",
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.x.w" : "fmv.x.d",
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FADD:
        case MI_RV32_FSUB:
        case MI_RV32_FMUL:
        case MI_RV32_FDIV: {
            if (ins->op == MI_RV32_FADD && ins->op_count == 4u) {
                const char *fmn = (ins->aux_id == 2u) ? "fmsub"
                                : (ins->aux_id == 3u) ? "fnmsub"
                                : (ins->aux_id == 4u) ? "fnmadd" : "fmadd";
                fprintf(out, "\t%s.%c %s, %s, %s, %s\n", fmn, (ins->width == 4u) ? 's' : 'd',
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg),
                        fp_name(ins->ops[2].u.preg), fp_name(ins->ops[3].u.preg));
                return;
            }
            const char *mn = (ins->op == MI_RV32_FADD) ? "fadd"
                           : (ins->op == MI_RV32_FSUB) ? "fsub"
                           : (ins->op == MI_RV32_FMUL) ? "fmul" : "fdiv";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_FNEG:
        case MI_RV32_FABS:
        case MI_RV32_FSQRT: {
            const char *mn = (ins->op == MI_RV32_FNEG) ? "fneg"
                           : (ins->op == MI_RV32_FABS) ? "fabs" : "fsqrt";
            fprintf(out, "\t%s.%c %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE: {
            const char *mn = (ins->op == MI_RV32_FEQ) ? "feq"
                           : (ins->op == MI_RV32_FLT) ? "flt" : "fle";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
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
        case MI_RV32_FCVT_F_WU: {
            const char *it = (ins->aux_width == 8u)
                             ? ((ins->op == MI_RV32_FCVT_F_W) ? "l" : "lu")
                             : ((ins->op == MI_RV32_FCVT_F_W) ? "w" : "wu");
            fprintf(out, "\tfcvt.%c.%s %s, %s\n", (ins->width == 4u) ? 's' : 'd', it,
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FCVT_W_F:
        case MI_RV32_FCVT_WU_F: {
            const char *it = (ins->aux_width == 8u)
                             ? ((ins->op == MI_RV32_FCVT_W_F) ? "l" : "lu")
                             : ((ins->op == MI_RV32_FCVT_W_F) ? "w" : "wu");
            fprintf(out, "\tfcvt.%s.%c %s, %s, rtz\n", it, (ins->width == 4u) ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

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
            const char *d = gp_name(ins->ops[0].u.preg);
            const char *p = gp_name(ins->ops[1].u.preg);
            const char *v = gp_name(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                if (rop == PIR_RMW_SUB) {
                    fprintf(out, "\tneg %s, %s\n", gp_name(RV32_SCRATCH_GP0), v);
                    fprintf(out, "\tamoadd.%c.aqrl %s, %s, (%s)\n", suf, d, gp_name(RV32_SCRATCH_GP0), p);
                } else {
                    const char *amo = (rop == PIR_RMW_XCHG) ? "amoswap"
                                    : (rop == PIR_RMW_ADD)  ? "amoadd"
                                    : (rop == PIR_RMW_AND)  ? "amoand"
                                    : (rop == PIR_RMW_OR)   ? "amoor" : "amoxor";
                    fprintf(out, "\t%s.%c.aqrl %s, %s, (%s)\n", amo, suf, d, v, p);
                }
            } else {
                /* Sub-word (1B / 2B) atomic RMW via 32-bit lr.w/sc.w on aligned word.
                 * Operands are pinned to a0/a1/a2; t4/t5/t6 (SCRATCH_GP0..2) are free.
                 * Preserve a5..a7 across the loop in case they hold live values. */
                uint32_t seq = ctx->local_lbl_seq++;
                const char *t_al = gp_name(RV32_SCRATCH_GP0); /* aligned addr */
                const char *t_sh = gp_name(RV32_SCRATCH_GP1); /* bit shift */
                const char *t_mk = gp_name(RV32_SCRATCH_GP2); /* shifted mask */
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddi sp, sp, -32\n");
                fprintf(out, "\tsd a5, 0(sp)\n\tsd a6, 8(sp)\n\tsd a7, 16(sp)\n");
                fprintf(out, "\tandi %s, %s, -4\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n", t_sh, p);
                fprintf(out, "\tslli %s, %s, 3\n", t_sh, t_sh);
                fprintf(out, "\tli %s, %u\n", t_mk, raw_mask);
                fprintf(out, "\tsllw %s, %s, %s\n", t_mk, t_mk, t_sh);
                fprintf(out, "%srmw_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (%s)\n", d, t_al);
                fprintf(out, "\tsrlw a5, %s, %s\n", d, t_sh);
                fprintf(out, "\tli a6, %u\n", raw_mask);
                fprintf(out, "\tand a5, a5, a6\n");
                switch (rop) {
                    case PIR_RMW_XCHG: fprintf(out, "\tmv a7, %s\n", v); break;
                    case PIR_RMW_ADD:  fprintf(out, "\taddw a7, a5, %s\n", v); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubw a7, a5, %s\n", v); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand a7, a5, %s\n", v); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor a7, a5, %s\n", v); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor a7, a5, %s\n", v); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tand a7, a7, a6\n");
                fprintf(out, "\tsllw a7, a7, %s\n", t_sh);
                fprintf(out, "\tnot a6, %s\n", t_mk);
                fprintf(out, "\tand a6, %s, a6\n", d);
                fprintf(out, "\tor a7, a6, a7\n");
                fprintf(out, "\tsc.w.aqrl a6, a7, (%s)\n", t_al);
                fprintf(out, "\tbnez a6, %srmw_%u\n", lp, seq);
                fprintf(out, "\tmv %s, a5\n", d);
                fprintf(out, "\tld a5, 0(sp)\n\tld a6, 8(sp)\n\tld a7, 16(sp)\n");
                fprintf(out, "\taddi sp, sp, 32\n");
            }
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            const char *d_old = gp_name(ins->ops[0].u.preg);
            const char *d_ok  = gp_name(ins->ops[1].u.preg);
            const char *p     = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_lbl_seq++;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tlr.%c.aqrl %s, (%s)\n", suf, d_old, p);
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                fprintf(out, "\tsc.%c.aqrl %s, %s, (%s)\n", suf, gp_name(RV32_SCRATCH_GP0), des, p);
                fprintf(out, "\tbnez %s, %scas_lp_%u\n", gp_name(RV32_SCRATCH_GP0), lp, seq);
                fprintf(out, "\tli %s, 1\n", d_ok);
                fprintf(out, "\tj %scas_done_%u\n", lp, seq);
                fprintf(out, "%scas_fail_%u:\n", lp, seq);
                fprintf(out, "\tli %s, 0\n", d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
            } else {
                const char *t_al = gp_name(RV32_SCRATCH_GP0);
                const char *t_sh = gp_name(RV32_SCRATCH_GP1);
                const char *t_mk = gp_name(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddi sp, sp, -32\n");
                fprintf(out, "\tsd a5, 0(sp)\n\tsd a6, 8(sp)\n\tsd a7, 16(sp)\n");
                fprintf(out, "\tandi %s, %s, -4\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n", t_sh, p);
                fprintf(out, "\tslli %s, %s, 3\n", t_sh, t_sh);
                fprintf(out, "\tli %s, %u\n", t_mk, raw_mask);
                fprintf(out, "\tsllw %s, %s, %s\n", t_mk, t_mk, t_sh);
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl a5, (%s)\n", t_al);
                fprintf(out, "\tsrlw %s, a5, %s\n", d_old, t_sh);
                fprintf(out, "\tli a6, %u\n", raw_mask);
                fprintf(out, "\tand %s, %s, a6\n", d_old, d_old);
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                fprintf(out, "\tand a7, %s, a6\n", des);
                fprintf(out, "\tsllw a7, a7, %s\n", t_sh);
                fprintf(out, "\tnot a6, %s\n", t_mk);
                fprintf(out, "\tand a5, a5, a6\n");
                fprintf(out, "\tor a7, a5, a7\n");
                fprintf(out, "\tsc.w.aqrl a6, a7, (%s)\n", t_al);
                fprintf(out, "\tbnez a6, %scas_lp_%u\n", lp, seq);
                fprintf(out, "\tli %s, 1\n", d_ok);
                fprintf(out, "\tj %scas_done_%u\n", lp, seq);
                fprintf(out, "%scas_fail_%u:\n", lp, seq);
                fprintf(out, "\tli %s, 0\n", d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
                fprintf(out, "\tld a5, 0(sp)\n\tld a6, 8(sp)\n\tld a7, 16(sp)\n");
                fprintf(out, "\taddi sp, sp, 32\n");
            }
            return;
        }

        case MI_RV32_J:
            fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC: {
            bool swap = false;
            MCond cc = ins->ops[2].u.cond;
            uint32_t tgt = redir_blk(ctx, ins->ops[3].u.block_id);
            if (!ctx->need_branch_relax) {
                const char *mn = pir_asm_rv_bcc_mnem(cc, &swap);
                MPReg a = swap ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MPReg b = swap ? ins->ops[0].u.preg : ins->ops[1].u.preg;
                fprintf(out, "\t%s %s, %s, %sF%u_B%u\n", mn, gp_name(a), gp_name(b), lp, mf->fn_index, tgt);
            } else {
                MCond inv = pir_asm_invert_cond(cc);
                const char *mn = pir_asm_rv_bcc_mnem(inv, &swap);
                MPReg a = swap ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MPReg b = swap ? ins->ops[0].u.preg : ins->ops[1].u.preg;
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\t%s %s, %s, %sbr_%u\n", mn, gp_name(a), gp_name(b), lp, seq);
                fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, tgt);
                fprintf(out, "%sbr_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_CALL: {
            const char *cname = ins->ops[0].u.sym.name;
            if (!pir_asm_rv_needs_sym_quote(cname) && pir_asm_is_bare_ident(cname, true, true)) {
                fputs("\tcall ", out);
                pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                fputc('\n', out);
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "%sC%u_%u:\n", lp, mf->fn_index, seq);
                if (pir_os_is_elf_unix(target->os)) {
                    fputs("\tauipc ra, %got_pcrel_hi(", out);
                    pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                    fputs(")\n", out);
                    fprintf(out, "\tld ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                    fputs("\tjalr ra, 0(ra)\n", out);
                } else {
                    fputs("\tauipc ra, %pcrel_hi(", out);
                    pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                    fputs(")\n", out);
                    fprintf(out, "\tjalr ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                }
            }
            return;
        }

        case MI_RV32_CALL_IND:
            fprintf(out, "\tjalr ra, %s, 0\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx_reg   = ins->ops[0].u.preg;
            const char *idx = gp_name(idx_reg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b  = redir_blk(ctx, jt->default_blk);
            /* Avoid RV32_SCRATCH_GP0 (t4), which regalloc uses to reload a spilled switch index. */
            MPReg sc0 = (idx_reg == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP1;
            MPReg sc1 = (idx_reg == RV32_SCRATCH_GP2) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP2;
            const char *t0  = gp_name(sc0);
            const char *t1  = gp_name(sc1);
            fprintf(out, "\tli %s, %u\n", t0, jt->num_entries);
            if (!ctx->need_branch_relax) {
                fprintf(out, "\tbgeu %s, %s, %sF%u_B%u\n", idx, t0, lp, mf->fn_index, def_b);
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tbltu %s, %s, %ssw_%u\n", idx, t0, lp, seq);
                fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, def_b);
                fprintf(out, "%ssw_%u:\n", lp, seq);
            }
            if (!pir_os_is_elf_unix(target->os)) {
                /* Bare-metal medany: 2 insns & 2 cycles shorter than PIC table-relative load! */
                uint32_t pc_seq = ctx->local_lbl_seq++;
                fprintf(out, "\tslli %s, %s, 3\n", t0, idx);
                fprintf(out, "%sjtp_%u:\n", lp, pc_seq);
                fprintf(out, "\tauipc %s, %%pcrel_hi(%sF%u_JT%u)\n", t1, lp, mf->fn_index, jtid);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tld %s, %%pcrel_lo(%sjtp_%u)(%s)\n", t0, lp, pc_seq, t0);
                fprintf(out, "\tjr %s\n", t0);
                fprintf(out, "\t.section .rodata\n\t.p2align 3\n");
                fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(out, "\t.quad %sF%u_B%u\n",
                            lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
                }
            } else {
                fprintf(out, "\tslli %s, %s, 2\n", t0, idx);
                fprintf(out, "\tlla %s, %sF%u_JT%u\n", t1, lp, mf->fn_index, jtid);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tlw %s, 0(%s)\n", t0, t0);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tjr %s\n", t0);
                fprintf(out, "\t.section .rodata\n\t.p2align 2\n");
                fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(out, "\t.word %sF%u_B%u - %sF%u_JT%u\n",
                            lp, mf->fn_index, redir_blk(ctx, jt->targets[k]),
                            lp, mf->fn_index, jtid);
                }
            }
            pir_asm_emit_section_directive(out, ctx->mod, target, mf->pir_fn->section,
                                           PIR_GSEG_DATA, false, false, true);
            return;
        }

        case MI_RV32_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_RV32_UNIMP:
            fprintf(out, "\tunimp\n");
            return;

        default:
            pir_asm_unexpected_op("rv64", ins->op);
    }
}

static uint32_t rv64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            return 32u;
        case MI_RV32_SWITCH_TBL:
            return 12u;
        case MI_RV32_LI: {
            int64_t v = ins->ops[1].u.imm;
            if (v >= -2048 && v <= 2047) return 1u;
            if (v >= INT32_MIN && v <= INT32_MAX) return 2u;
            return 8u;
        }
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 11u;
        }
        case MI_RV32_TLS_ADDR:
        case MI_RV32_CALL:
            return 3u;
        case MI_RV32_BCC:
            return 2u;
        default:
            return 1u;
    }
}

static bool rv64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)em->ctx;
    ctx->mod = mod;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += rv64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 900u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_rv_needs_sym_quote);
    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_RV32_J, false, emit_inst, ctx);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_rv_needs_sym_quote);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_rv64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)calloc(1u, sizeof(Rv64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_rv_needs_sym_quote, rv64_emit_function);
    ctx->base.header_prefix = "# Generated by pirc (RISC-V 64-bit RV64IMAFD / LP64D)\n";
}

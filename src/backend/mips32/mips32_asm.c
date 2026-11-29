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
    FILE                *out;
    const PirTargetSpec *target;
    uint32_t             local_seq;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    PIR_VEC(uint64_t)    f64_pool;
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

static bool mips32_needs_sym_quote(const char *s) {
    if (!s || !s[0]) return true;
    static const char *const KW[] = {
        "zero", "at", "gp", "sp", "fp", "ra",
        "v0", "v1", "a0", "a1", "a2", "a3",
        "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8",
        "k0", "k1"
    };
    for (size_t i = 0u; i < sizeof(KW) / sizeof(KW[0]); ++i) {
        if (strcmp(s, KW[i]) == 0) return true;
    }
    return false;
}

static bool mips32_is_bare_call_sym(const char *s) {
    if (!s || !s[0] || mips32_needs_sym_quote(s)) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return false;
    }
    for (const char *p = s + 1; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

static void mips32_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, mips32_needs_sym_quote);
}

static uint32_t add_f64_const(Mips32AsmCtx *ctx, uint64_t bits) {
    for (uint32_t i = 0u; i < ctx->f64_pool.len; ++i) {
        if (ctx->f64_pool.data[i] == bits) return i;
    }
    uint32_t id = ctx->f64_pool.len;
    PIR_VEC_PUSH(&ctx->f64_pool, bits);
    return id;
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
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    bool want_ne = false;
    const char *b_op = NULL;
    const char *inv_op = NULL;

    switch (c) {
        case MCOND_EQ:
            b_op = "beq"; inv_op = "bne";
            break;
        case MCOND_NE:
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            b_op = "bne"; inv_op = "beq";
            break;
        case MCOND_LT:
            fprintf(out, "\tslt $1, %s, %s\n", rs1, rs2);
            want_ne = true;
            break;
        case MCOND_GE:
            fprintf(out, "\tslt $1, %s, %s\n", rs1, rs2);
            want_ne = false;
            break;
        case MCOND_GT:
            fprintf(out, "\tslt $1, %s, %s\n", rs2, rs1);
            want_ne = true;
            break;
        case MCOND_LE:
            fprintf(out, "\tslt $1, %s, %s\n", rs2, rs1);
            want_ne = false;
            break;
        case MCOND_CC:
            fprintf(out, "\tsltu $1, %s, %s\n", rs1, rs2);
            want_ne = true;
            break;
        case MCOND_CS:
            fprintf(out, "\tsltu $1, %s, %s\n", rs1, rs2);
            want_ne = false;
            break;
        case MCOND_HI:
            fprintf(out, "\tsltu $1, %s, %s\n", rs2, rs1);
            want_ne = true;
            break;
        case MCOND_LS:
            fprintf(out, "\tsltu $1, %s, %s\n", rs2, rs1);
            want_ne = false;
            break;
    }

    const char *a = b_op ? rs1 : "$1";
    const char *b = b_op ? rs2 : "$0";
    const char *mn  = b_op ? b_op   : (want_ne ? "bne" : "beq");
    const char *inv = b_op ? inv_op : (want_ne ? "beq" : "bne");

    if (ctx->need_branch_relax) {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %s, %s, %sBRX%u\n\tnop\n", inv, a, b, lp, seq);
        fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, mf->fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        fprintf(out, "\t%s %s, %s, %sBB%u_%u\n\tnop\n", mn, a, b, lp, mf->fn_index, dst_blk);
    }
}

static bool mips32_emit_header_clean(PirCodeEmitter *em, const PirModule *mod,
                                     const PirTargetSpec *target) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)em->ctx;
    fputs("\t.set mips32r2\n", ctx->out);
    fputs("\t.set nomicromips\n", ctx->out);
    fputs("\t.set nomips16\n", ctx->out);
    pir_asm_emit_section_directive(ctx->out, mod, target, NULL, PIR_GSEG_RODATA, false, false, true);
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static void emit_mask_subword(FILE *out, const char *dst, const char *src, uint32_t wmask) {
    fprintf(out, "\tandi %s, %s, %u\n", dst, src, (unsigned)wmask);
}

static uint32_t mips32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return 32u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return 28u;
    if (ins->op == MI_RV32_SWITCH_TBL) return 16u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return 14u;
    if (ins->op == MI_RV32_BCC || ins->op == MI_RV32_CALL ||
        ins->op == MI_RV32_LI || ins->op == MI_RV32_SYM_ADDR ||
        ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_LOAD_IMM_F64) {
        return 5u;
    }
    return 3u;
}

static void emit_inst(Mips32AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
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
            fprintf(out, "\tdiv $0, %s, %s\n\tmflo %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_DIVU:
            fprintf(out, "\tdivu $0, %s, %s\n\tmflo %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REM:
            fprintf(out, "\tdiv $0, %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REMU:
            fprintf(out, "\tdivu $0, %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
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

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            const char *mn = (ins->op == MI_RV32_FEQ) ? "c.eq"
                           : (ins->op == MI_RV32_FLT) ? "c.olt" : "c.ole";
            const char *rd = gp_name(ins->ops[0].u.preg);
            fprintf(out, "\t%s.%c %s, %s\n", mn, ins->width == 4u ? 's' : 'd',
                    fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            fprintf(out, "\taddu %s, $0, $0\n", rd);
            fprintf(out, "\taddiu $1, $0, 1\n");
            fprintf(out, "\tmovt %s, $1, $fcc0\n", rd);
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
            if (mips32_is_bare_call_sym(cname)) {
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
            if (jt->min_val == 0) {
                fprintf(out, "\taddu $24, %s, $0\n", rv);
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                fprintf(out, "\taddiu $24, %s, %" PRId64 "\n", rv, -jt->min_val);
            } else {
                emit_li32(out, "$25", jt->min_val);
                fprintf(out, "\tsubu $24, %s, $25\n", rv);
            }
            emit_li32(out, "$25", (int64_t)jt->num_entries);
            emit_branch_cond(ctx, mf, MCOND_CS, "$24", "$25", def_b);
            fprintf(out, "\tlui $25, %%hi(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddiu $25, $25, %%lo(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\tsll $24, $24, 2\n");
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

static bool mips32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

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

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", mips32_needs_sym_quote);
    fputs("\t.set push\n\t.set noreorder\n\t.set nomacro\n\t.set noat\n", out);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) {
            fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_live = b + 1u;
        while (next_live < mf->blocks.len && blk_skip && blk_skip[next_live]) next_live++;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_RV32_J && j + 1u == blk->insts.len &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
        }
    }

    fputs("\t.set pop\n", out);
    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, mips32_needs_sym_quote);

    if (ctx->f64_pool.len > 0u) {
        fputs("\t.section .rodata\n", out);
        fputs("\t.p2align 3\n", out);
        for (uint32_t i = 0u; i < ctx->f64_pool.len; ++i) {
            fprintf(out, "%sFC%u_%u:\n", lp, mf->fn_index, i);
            fprintf(out, "\t.8byte 0x%" PRIx64 "\n", ctx->f64_pool.data[i]);
        }
        fputc('\n', out);
    }

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool mips32_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, mips32_needs_sym_quote);
}

static bool mips32_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)em->ctx;
    PIR_VEC_FREE(&ctx->f64_pool);
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_mips32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Mips32AsmCtx *ctx = (Mips32AsmCtx *)calloc(1u, sizeof(Mips32AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = mips32_emit_header_clean;
    em->emit_function      = mips32_emit_function;
    em->emit_globals       = mips32_emit_globals;
    em->emit_module_footer = mips32_emit_footer;
}

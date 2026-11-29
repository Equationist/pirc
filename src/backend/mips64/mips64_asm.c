/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 64-bit (MIPS64r2 BE/LE, N64 ABI) GAS/LLVM-MC Assembly Emitter (ELF).
 *
 * Emits strict `.set noreorder` / `.set noat` / `.set nomacro` 64-bit MIPS64r2
 * assembly (`daddu`, `dsubu`, `dmult`/`dmultu`, `ddiv`/`ddivu`, `ld`/`sd`,
 * `dmfc1`/`dmtc1`, `cvt.{s,d}.l`, `trunc.l.{s,d}`, `lld`/`scd` + `sync`).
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
} Mips64AsmCtx;

static uint32_t redir_blk(const Mips64AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static const char *MIPS64_GP_NAMES[32] = {
    "$0",  "$1",  "$2",  "$3",  "$4",  "$5",  "$6",  "$7",
    "$8",  "$9",  "$10", "$11", "$12", "$13", "$14", "$15",
    "$16", "$17", "$18", "$19", "$20", "$21", "$22", "$23",
    "$24", "$25", "$26", "$27", "$28", "$sp", "$fp", "$ra"
};

static const char *MIPS64_FP_NAMES[32] = {
    "$f0",  "$f1",  "$f2",  "$f3",  "$f4",  "$f5",  "$f6",  "$f7",
    "$f8",  "$f9",  "$f10", "$f11", "$f12", "$f13", "$f14", "$f15",
    "$f16", "$f17", "$f18", "$f19", "$f20", "$f21", "$f22", "$f23",
    "$f24", "$f25", "$f26", "$f27", "$f28", "$f29", "$f30", "$f31"
};

static const char *gp_name(MPReg p) {
    return MIPS64_GP_NAMES[mips_reg_num(p) & 31u];
}

static const char *fp_name(MPReg p) {
    return MIPS64_FP_NAMES[mips_reg_num(p) & 31u];
}

static bool mips64_needs_sym_quote(const char *s) {
    if (!s || !s[0]) return true;
    static const char *const KW[] = {
        "zero", "at", "gp", "sp", "fp", "ra",
        "v0", "v1", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8",
        "k0", "k1"
    };
    for (size_t i = 0u; i < sizeof(KW) / sizeof(KW[0]); ++i) {
        if (strcmp(s, KW[i]) == 0) return true;
    }
    return false;
}

static bool mips64_is_bare_call_sym(const char *s) {
    if (!s || !s[0] || mips64_needs_sym_quote(s)) return false;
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

static void mips64_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, mips64_needs_sym_quote);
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
    /* Negative 32-bit sign-extended (0xFFFFFFFF80000000 .. 0xFFFFFFFFFFFF7FFF) */
    if ((u >> 31u) == UINT64_C(0x1FFFFFFFF)) {
        uint32_t hi16 = (uint32_t)((u >> 16u) & 0xFFFFu);
        uint32_t lo16 = (uint32_t)(u & 0xFFFFu);
        fprintf(out, "\tlui %s, %u\n", rd, (unsigned)hi16);
        if (lo16 != 0u) {
            fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)lo16);
        }
        return;
    }
    /* General 64-bit constant: assemble four 16-bit chunks */
    uint32_t c3 = (uint32_t)((u >> 48u) & 0xFFFFu);
    uint32_t c2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t c1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t c0 = (uint32_t)(u & 0xFFFFu);
    if (c3 != 0u) {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)c3);
        fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
        if (c2 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c2);
    } else {
        fprintf(out, "\tori %s, $0, %u\n", rd, (unsigned)c2);
    }
    fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
    if (c1 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c1);
    fprintf(out, "\tdsll %s, %s, 16\n", rd, rd);
    if (c0 != 0u) fprintf(out, "\tori %s, %s, %u\n", rd, rd, (unsigned)c0);
}

static void emit_branch_cond(Mips64AsmCtx *ctx, const MFunc *mf, MCond c,
                             const char *rs1, const char *rs2, uint32_t dst_blk) {
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    bool want_ne = false;
    const char *b_op = NULL;
    const char *inv_op = NULL;

    switch (c) {
        case MCOND_EQ: b_op = "beq"; inv_op = "bne"; break;
        case MCOND_NE:
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            b_op = "bne"; inv_op = "beq"; break;
        case MCOND_LT: fprintf(out, "\tslt $1, %s, %s\n", rs1, rs2);  want_ne = true;  break;
        case MCOND_GE: fprintf(out, "\tslt $1, %s, %s\n", rs1, rs2);  want_ne = false; break;
        case MCOND_GT: fprintf(out, "\tslt $1, %s, %s\n", rs2, rs1);  want_ne = true;  break;
        case MCOND_LE: fprintf(out, "\tslt $1, %s, %s\n", rs2, rs1);  want_ne = false; break;
        case MCOND_CC: fprintf(out, "\tsltu $1, %s, %s\n", rs1, rs2); want_ne = true;  break;
        case MCOND_CS: fprintf(out, "\tsltu $1, %s, %s\n", rs1, rs2); want_ne = false; break;
        case MCOND_HI: fprintf(out, "\tsltu $1, %s, %s\n", rs2, rs1); want_ne = true;  break;
        case MCOND_LS: fprintf(out, "\tsltu $1, %s, %s\n", rs2, rs1); want_ne = false; break;
    }

    const char *a   = b_op ? rs1 : "$1";
    const char *b   = b_op ? rs2 : "$0";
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

static bool mips64_emit_header(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    Mips64AsmCtx *ctx = (Mips64AsmCtx *)em->ctx;
    fputs("\t.set mips64r2\n", ctx->out);
    fputs("\t.set nomicromips\n", ctx->out);
    fputs("\t.set nomips16\n", ctx->out);
    pir_asm_emit_section_directive(ctx->out, mod, target, NULL, PIR_GSEG_RODATA, false, false, true);
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static uint32_t mips64_max_inst_words(const MInst *ins) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return 36u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return 30u;
    if (ins->op == MI_RV32_SWITCH_TBL) return 16u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return 18u;
    if (ins->op == MI_RV32_LI) return 8u;
    if (ins->op == MI_RV32_BCC || ins->op == MI_RV32_CALL ||
        ins->op == MI_RV32_SYM_ADDR || ins->op == MI_RV32_TLS_ADDR) return 6u;
    return 3u;
}

static void emit_inst(Mips64AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            emit_li64(out, gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tdaddu %s, %s, $0\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tdaddu %s, $sp, $0\n", gp_name(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tdaddu $sp, %s, $0\n", gp_name(ins->ops[0].u.preg));
            }
            return;

        case MI_RV32_SYM_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            /* CKSEG0 (0xffffffff8010xxxx) and Linux non-PIC sym32 addresses fit in signed 32 bits (%hi/%lo). */
            fprintf(out, "\tlui %s, %%hi(", rd);
            mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            fprintf(out, "\tdaddiu %s, %s, %%lo(", rd, rd);
            mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(")\n", out);
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            if (target->os == PIR_OS_BAREMETAL) {
                fprintf(out, "\tlui %s, %%hi(", rd);
                mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\tdaddiu %s, %s, %%lo(", rd, rd);
                mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
            } else {
                fputs("\t.set push\n\t.set mips64r2\n\trdhwr $1, $29\n\t.set pop\n", out);
                fprintf(out, "\tlui %s, %%tprel_hi(", rd);
                mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\tdaddiu %s, %s, %%tprel_lo(", rd, rd);
                mips64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs(")\n", out);
                fprintf(out, "\tdaddu %s, %s, $1\n", rd, rd);
            }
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
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "lwc1" : "ldc1",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", ins->width == 4u ? "swc1" : "sdc1",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ADD:
            fprintf(out, "\t%s %s, %s, %s\n", ins->width == 4u ? "addu" : "daddu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SUB:
            fprintf(out, "\t%s %s, %s, %s\n", ins->width == 4u ? "subu" : "dsubu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ADDI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", ins->width == 4u ? "addiu" : "daddiu",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_MUL:
            if (ins->width == 4u) {
                fprintf(out, "\tmul %s, %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\tdmult %s, %s\n\tmflo %s\n",
                        gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            }
            return;
        case MI_RV32_MULH:
            fprintf(out, "\tdmult %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_MULHU:
            fprintf(out, "\tdmultu %s, %s\n\tmfhi %s\n",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_DIV:
            fprintf(out, "\t%s $0, %s, %s\n\tmflo %s\n", ins->width == 4u ? "div" : "ddiv",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_DIVU:
            fprintf(out, "\t%s $0, %s, %s\n\tmflo %s\n", ins->width == 4u ? "divu" : "ddivu",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REM:
            fprintf(out, "\t%s $0, %s, %s\n\tmfhi %s\n", ins->width == 4u ? "div" : "ddiv",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
            return;
        case MI_RV32_REMU:
            fprintf(out, "\t%s $0, %s, %s\n\tmfhi %s\n", ins->width == 4u ? "divu" : "ddivu",
                    gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg));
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
            bool w32 = (ins->width == 4u);
            const char *mn = (ins->op == MI_RV32_SLL) ? (w32 ? "sllv" : "dsllv")
                           : (ins->op == MI_RV32_SRL) ? (w32 ? "srlv" : "dsrlv")
                                                      : (w32 ? "srav" : "dsrav");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_SLLI: case MI_RV32_SRLI: case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            if (ins->width == 4u) {
                const char *mn = (ins->op == MI_RV32_SLLI) ? "sll"
                               : (ins->op == MI_RV32_SRLI) ? "srl" : "sra";
                fprintf(out, "\t%s %s, %s, %u\n", mn,
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), sh & 31u);
            } else {
                sh &= 63u;
                if (sh >= 32u) {
                    const char *mn = (ins->op == MI_RV32_SLLI) ? "dsll32"
                                   : (ins->op == MI_RV32_SRLI) ? "dsrl32" : "dsra32";
                    fprintf(out, "\t%s %s, %s, %u\n", mn,
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), sh - 32u);
                } else {
                    const char *mn = (ins->op == MI_RV32_SLLI) ? "dsll"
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
            if (ins->width == 8u || ins->width == 4u) {
                bool w64 = (ins->width == 8u);
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, 0(%s)\n", w64 ? "lld" : "ll", rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\t%s $24, %s, %s\n", w64 ? "daddu" : "addu", rd, val); break;
                    case PIR_RMW_SUB:  fprintf(out, "\t%s $24, %s, %s\n", w64 ? "dsubu" : "subu", rd, val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor $24, %s, %s\n",   rd, val); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor $24, %s, %s\n",  rd, val); break;
                    case PIR_RMW_XCHG: fprintf(out, "\tdaddu $24, %s, $0\n", val);    break;
                }
                fprintf(out, "\t%s $24, 0(%s)\n", w64 ? "scd" : "sc", ptr);
                fprintf(out, "\tbeq $24, $0, %sARM_%u\n\tnop\n", lp, seq);
                if (!w64) {
                    /* Zero-extend 32-bit old value in rd? Keep canonical sign-ext (ll sign-extends!). */
                }
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\tdaddiu $1, $0, -4\n");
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
            if (ins->width == 8u || ins->width == 4u) {
                bool w64 = (ins->width == 8u);
                if (!w64) {
                    /* Sign-extend exp into $25 so it matches ll's sign-extended 64-bit result! */
                    fprintf(out, "\tsll $25, %s, 0\n", exp);
                }
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\t%s %s, 0(%s)\n", w64 ? "lld" : "ll", r_old, ptr);
                fprintf(out, "\tbne %s, %s, %sCASF_%u\n\tnop\n", r_old, w64 ? exp : "$25", lp, seq);
                fprintf(out, "\tdaddu $24, %s, $0\n", des);
                fprintf(out, "\t%s $24, 0(%s)\n", w64 ? "scd" : "sc", ptr);
                fprintf(out, "\tbeq $24, $0, %sCAS_%u\n\tnop\n", lp, seq);
                fprintf(out, "\tdaddiu %s, $0, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tdaddu %s, $0, $0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\tdaddiu $1, $0, -4\n");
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
                fprintf(out, "\tdaddiu %s, $0, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n\tnop\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tdaddu %s, $24, $0\n", r_old);
                fprintf(out, "\tdaddu %s, $0, $0\n", r_ok);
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
            fprintf(out, "\t%s %s, %s\n", ins->width == 4u ? "mtc1" : "dmtc1",
                    gp_name(ins->ops[1].u.preg), fp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\t%s %s, %s\n", ins->width == 4u ? "mfc1" : "dmfc1",
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_LOAD_IMM_F64: {
            emit_li64(out, "$1", ins->ops[1].u.imm);
            fprintf(out, "\tdmtc1 $1, %s\n", fp_name(ins->ops[0].u.preg));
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
            fprintf(out, "\tdaddu %s, $0, $0\n", rd);
            fprintf(out, "\tdaddiu $1, $0, 1\n");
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
            /* Signed int (aux_width 4 = i32, 8 = i64) -> f32/f64 */
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            bool i64 = (ins->aux_width == 8u);
            fprintf(out, "\t%s %s, $f23\n", i64 ? "dmtc1" : "mtc1", rs);
            fprintf(out, "\tcvt.%c.%c %s, $f23\n", ins->width == 4u ? 's' : 'd', i64 ? 'l' : 'w', fd);
            return;
        }

        case MI_RV32_FCVT_F_WU: {
            /* Unsigned int (aux_width 4 = u32 zero-extended in 64-bit, 8 = u64) -> f32/f64 */
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            bool i64 = (ins->aux_width == 8u);
            if (!i64) {
                /* u32 zero-extended to 64-bit fits directly in signed i64! */
                fprintf(out, "\tdext $1, %s, 0, 32\n", rs);
                fprintf(out, "\tdmtc1 $1, $f23\n");
                fprintf(out, "\tcvt.%c.l %s, $f23\n", ins->width == 4u ? 's' : 'd', fd);
            } else {
                /* u64 -> f32/f64: if msb==0 cvt.{s,d}.l; else ((u>>1)|(u&1)) -> cvt -> *2.0 (round-to-odd exact!). */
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
            return;
        }

        case MI_RV32_FCVT_W_F: {
            /* f32/f64 -> signed i32 (aux_width 4) or i64 (aux_width 8) */
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            bool i64 = (ins->aux_width == 8u);
            fprintf(out, "\ttrunc.%c.%c $f23, %s\n", i64 ? 'l' : 'w', ins->width == 4u ? 's' : 'd', fs);
            fprintf(out, "\t%s %s, $f23\n", i64 ? "dmfc1" : "mfc1", rd);
            return;
        }

        case MI_RV32_FCVT_WU_F: {
            /* f32/f64 -> unsigned u32 (aux_width 4) or u64 (aux_width 8), caller handles [sat]/[trap]. */
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            bool i64 = (ins->aux_width == 8u);
            if (!i64) {
                /* u32 fits directly in signed i64! */
                fprintf(out, "\ttrunc.l.%c $f23, %s\n", ins->width == 4u ? 's' : 'd', fs);
                fprintf(out, "\tdmfc1 %s, $f23\n", rd);
                fprintf(out, "\tsll %s, %s, 0\n", rd, rd);
            } else {
                uint32_t seq = ctx->local_seq++;
                /* 2^63 = 0x43E0000000000000 in f64 (exact!) */
                if (ins->width == 4u) {
                    fprintf(out, "\tcvt.d.s $f23, %s\n", fs);
                } else {
                    fprintf(out, "\tmov.d $f23, %s\n", fs);
                }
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
            if (mips64_is_bare_call_sym(cname)) {
                fprintf(out, "\tjal %s\n\tnop\n", cname);
            } else {
                fputs("\tlui $25, %hi(", out);
                mips64_emit_sym(out, target, cname);
                fputs(")\n\tdaddiu $25, $25, %lo(", out);
                mips64_emit_sym(out, target, cname);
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
                fprintf(out, "\tdaddu $24, %s, $0\n", rv);
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                fprintf(out, "\tdaddiu $24, %s, %" PRId64 "\n", rv, -jt->min_val);
            } else {
                emit_li64(out, "$25", jt->min_val);
                fprintf(out, "\tdsubu $24, %s, $25\n", rv);
            }
            emit_li64(out, "$25", (int64_t)jt->num_entries);
            emit_branch_cond(ctx, mf, MCOND_CS, "$24", "$25", def_b);
            fprintf(out, "\tlui $25, %%hi(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\tdaddiu $25, $25, %%lo(%sJT%u_%u)\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\tdsll $24, $24, 2\n");
            fprintf(out, "\tdaddu $24, $25, $24\n");
            fprintf(out, "\tlw $1, 0($24)\n");
            fprintf(out, "\tdaddu $1, $25, $1\n");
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
            pir_asm_unexpected_op("mips64", ins->op);
    }
}

static bool mips64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Mips64AsmCtx *ctx = (Mips64AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += mips64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 24000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", mips64_needs_sym_quote);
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
    pir_asm_emit_func_epilogue(out, mod, target, mf, mips64_needs_sym_quote);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool mips64_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    Mips64AsmCtx *ctx = (Mips64AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, mips64_needs_sym_quote);
}

static bool mips64_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    Mips64AsmCtx *ctx = (Mips64AsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_mips64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Mips64AsmCtx *ctx = (Mips64AsmCtx *)calloc(1u, sizeof(Mips64AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = mips64_emit_header;
    em->emit_function      = mips64_emit_function;
    em->emit_globals       = mips64_emit_globals;
    em->emit_module_footer = mips64_emit_footer;
}

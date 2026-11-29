/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) GAS/LLVM-MC Assembly Emitter (ELF).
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
    PIR_VEC(uint32_t)    f32_pool;
    PIR_VEC(uint64_t)    f64_pool;
} Ppc64AsmCtx;

static uint32_t redir_blk(const Ppc64AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static unsigned gp_num(MPReg p) {
    return (unsigned)(ppc_reg_num(p) & 31u);
}

static unsigned fp_num(MPReg p) {
    return (unsigned)(ppc_reg_num(p) & 31u);
}

static bool ppc64_needs_sym_quote(const char *s) {
    (void)s;
    return false;
}

static bool ppc64_sym_requires_alias(const char *s) {
    if (!s || !s[0]) return true;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return true;
    }
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.')) {
            return true;
        }
    }
    return false;
}

static void ppc64_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, ppc64_needs_sym_quote);
}

static void ppc64_prepare_op_sym(Ppc64AsmCtx *ctx, const char *name, char *alias_buf, size_t alias_sz) {
    if (!ppc64_sym_requires_alias(name)) {
        alias_buf[0] = '\0';
        return;
    }
    uint32_t seq = ctx->local_seq++;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    snprintf(alias_buf, alias_sz, "%sP6S%u", lp, seq);
    fprintf(ctx->out, "\t.set %s, ", alias_buf);
    ppc64_emit_sym(ctx->out, ctx->target, name);
    fputc('\n', ctx->out);
}

static uint32_t add_f32_const(Ppc64AsmCtx *ctx, uint32_t bits) {
    for (uint32_t i = 0u; i < ctx->f32_pool.len; ++i) {
        if (ctx->f32_pool.data[i] == bits) return i;
    }
    uint32_t id = ctx->f32_pool.len;
    PIR_VEC_PUSH(&ctx->f32_pool, bits);
    return id;
}

static uint32_t add_f64_const(Ppc64AsmCtx *ctx, uint64_t bits) {
    for (uint32_t i = 0u; i < ctx->f64_pool.len; ++i) {
        if (ctx->f64_pool.data[i] == bits) return i;
    }
    uint32_t id = ctx->f64_pool.len;
    PIR_VEC_PUSH(&ctx->f64_pool, bits);
    return id;
}

static void emit_li64(FILE *out, unsigned rd, int64_t v) {
    if (v >= -32768 && v <= 32767) {
        fprintf(out, "\tli %u, %d\n", rd, (int)v);
        return;
    }
    if (v >= -2147483648LL && v <= 2147483647LL) {
        uint32_t u = (uint32_t)(int32_t)v;
        int16_t hi = (int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        fprintf(out, "\tlis %u, %d\n", rd, (int)hi);
        if (lo != 0u) {
            fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)lo);
        }
        return;
    }
    uint64_t u = (uint64_t)v;
    int16_t  w3 = (int16_t)((u >> 48u) & 0xFFFFu);
    uint32_t w2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t w1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t w0 = (uint32_t)(u & 0xFFFFu);
    if (w3 == 0 && w2 < 32768u) {
        fprintf(out, "\tli %u, %u\n", rd, (unsigned)w2);
    } else if (w3 == -1 && w2 >= 32768u) {
        fprintf(out, "\tli %u, %d\n", rd, (int)(int16_t)w2);
    } else {
        fprintf(out, "\tlis %u, %d\n", rd, (int)w3);
        if (w2 != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)w2);
    }
    fprintf(out, "\tsldi %u, %u, 32\n", rd, rd);
    if (w1 != 0u) fprintf(out, "\toris %u, %u, %u\n", rd, rd, (unsigned)w1);
    if (w0 != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)w0);
}

static void emit_bc(Ppc64AsmCtx *ctx, const MFunc *mf, MCond c, uint32_t dst_blk) {
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    const char *mn = "beq";
    const char *inv = "bne";

    switch (c) {
        case MCOND_EQ: mn = "beq"; inv = "bne"; break;
        case MCOND_NE: mn = "bne"; inv = "beq"; break;
        case MCOND_LT: case MCOND_CC: case MCOND_MI: mn = "blt"; inv = "bge"; break;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: mn = "bge"; inv = "blt"; break;
        case MCOND_GT: case MCOND_HI: mn = "bgt"; inv = "ble"; break;
        case MCOND_LE: case MCOND_LS: mn = "ble"; inv = "bgt"; break;
        case MCOND_VS: case MCOND_P:  mn = "bun"; inv = "bnu"; break;
        case MCOND_VC: case MCOND_NP: mn = "bnu"; inv = "bun"; break;
    }
    if (ctx->need_branch_relax) {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %sBRX%u\n", inv, lp, seq);
        fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        fprintf(out, "\t%s %sBB%u_%u\n", mn, lp, mf->fn_index, dst_blk);
    }
}

static bool ppc64_emit_header(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)em->ctx;
    fputs("\t.abiversion 2\n", ctx->out);
    pir_asm_emit_section_directive(ctx->out, mod, target, NULL, PIR_GSEG_RODATA, false, false, true);
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static void emit_inst(Ppc64AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_PPC_LI:
            emit_li64(out, gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_MR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmr %u, %u\n", gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmr %u, 1\n", gp_num(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmr 1, %u\n", gp_num(ins->ops[0].u.preg));
            }
            return;

        case MI_PPC_MFLR:
            fprintf(out, "\tmflr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MTLR:
            fprintf(out, "\tmtlr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_STWU:
            fprintf(out, "\tstdu 1, %" PRId64 "(1)\n", ins->ops[0].u.imm);
            return;

        case MI_PPC_SYM_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            char abuf[64];
            ppc64_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            fprintf(out, "\taddis %u, 2, ", rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@toc@ha\n", out);
            fprintf(out, "\taddi %u, %u, ", rd, rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@toc@l\n", out);
            return;
        }

        case MI_PPC_TLS_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            char abuf[64];
            ppc64_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            if (target->os == PIR_OS_BAREMETAL) {
                fprintf(out, "\taddis %u, 2, ", rd);
                if (abuf[0]) fputs(abuf, out);
                else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs("@toc@ha\n", out);
                fprintf(out, "\taddi %u, %u, ", rd, rd);
                if (abuf[0]) fputs(abuf, out);
                else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs("@toc@l\n", out);
            } else {
                fprintf(out, "\taddis %u, 13, ", rd);
                if (abuf[0]) fputs(abuf, out);
                else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs("@tprel@ha\n", out);
                fprintf(out, "\taddi %u, %u, ", rd, rd);
                if (abuf[0]) fputs(abuf, out);
                else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
                fputs("@tprel@l\n", out);
            }
            return;
        }

        case MI_PPC_LD: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            unsigned rb = gp_num(ins->ops[1].u.preg);
            int64_t  d  = ins->ops[2].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\tlbz %u, %" PRId64 "(%u)\n", rd, d, rb);
                if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->is_signed ? "lha" : "lhz", rd, d, rb);
            } else if (ins->width == 4u) {
                if (ins->is_signed && (d & 3) == 0) {
                    fprintf(out, "\tlwa %u, %" PRId64 "(%u)\n", rd, d, rb);
                } else {
                    fprintf(out, "\tlwz %u, %" PRId64 "(%u)\n", rd, d, rb);
                    if (ins->is_signed) fprintf(out, "\textsw %u, %u\n", rd, rd);
                }
            } else {
                fprintf(out, "\tld %u, %" PRId64 "(%u)\n", rd, d, rb);
            }
            return;
        }

        case MI_PPC_ST: {
            const char *mn = (ins->width == 1u) ? "stb"
                           : (ins->width == 2u) ? "sth"
                           : (ins->width == 4u) ? "stw" : "std";
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", mn,
                    gp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FLD:
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->width == 4u ? "lfs" : "lfd",
                    fp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FST:
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->width == 4u ? "stfs" : "stfd",
                    fp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_SUB:
            fprintf(out, "\tsubf %u, %u, %u\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_ADD:   case MI_PPC_MULLW: case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW: {
            bool w64 = (ins->width == 8u);
            const char *mn = (ins->op == MI_PPC_ADD)    ? "add"
                           : (ins->op == MI_PPC_MULLW)  ? (w64 ? "mulld"  : "mullw")
                           : (ins->op == MI_PPC_MULHW)  ? (w64 ? "mulhd"  : "mulhw")
                           : (ins->op == MI_PPC_MULHWU) ? (w64 ? "mulhdu" : "mulhwu")
                           : (ins->op == MI_PPC_DIVW)   ? (w64 ? "divd"   : "divw")
                           : (ins->op == MI_PPC_DIVWU)  ? (w64 ? "divdu"  : "divwu")
                           : (ins->op == MI_PPC_AND)    ? "and"
                           : (ins->op == MI_PPC_OR)     ? "or"
                           : (ins->op == MI_PPC_XOR)    ? "xor"
                           : (ins->op == MI_PPC_SLW)    ? (w64 ? "sld"    : "slw")
                           : (ins->op == MI_PPC_SRW)    ? (w64 ? "srd"    : "srw")
                                                        : (w64 ? "srad"   : "sraw");
            fprintf(out, "\t%s %u, %u, %u\n", mn,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            return;
        }

        case MI_PPC_ADDI: case MI_PPC_ANDI: case MI_PPC_ORI: case MI_PPC_XORI:
        case MI_PPC_SLWI: case MI_PPC_SRWI: case MI_PPC_SRAWI: {
            bool w64 = (ins->width == 8u);
            const char *mn = (ins->op == MI_PPC_ADDI)  ? "addi"
                           : (ins->op == MI_PPC_ANDI)  ? "andi."
                           : (ins->op == MI_PPC_ORI)   ? "ori"
                           : (ins->op == MI_PPC_XORI)  ? "xori"
                           : (ins->op == MI_PPC_SLWI)  ? (w64 ? "sldi"  : "slwi")
                           : (ins->op == MI_PPC_SRWI)  ? (w64 ? "srdi"  : "srwi")
                                                       : (w64 ? "sradi" : "srawi");
            fprintf(out, "\t%s %u, %u, %" PRId64 "\n", mn,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_PPC_EXTSB:
            if (ins->aux_id == 1u) {
                /* Zero-extend 32 -> 64 (clrldi rd, rs, 32) */
                fprintf(out, "\tclrldi %u, %u, 32\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\textsb %u, %u\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_EXTSH:
            fprintf(out, "\t%s %u, %u\n", ins->width == 8u ? "extsw" : "extsh",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPW:
            fprintf(out, "\t%s 0, %u, %u\n", ins->width == 8u ? "cmpd" : "cmpw",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPWI:
            fprintf(out, "\t%s 0, %u, %" PRId64 "\n", ins->width == 8u ? "cmpdi" : "cmpwi",
                    gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_CMPLW:
            fprintf(out, "\t%s 0, %u, %u\n", ins->width == 8u ? "cmpld" : "cmplw",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPLWI:
            fprintf(out, "\t%s 0, %u, %" PRId64 "\n", ins->width == 8u ? "cmpldi" : "cmplwi",
                    gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_SETCC: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            MCond c = ins->ops[1].u.cond;
            unsigned rot = 3u;
            bool inv = false;
            switch (c) {
                case MCOND_LT: case MCOND_CC: case MCOND_MI: rot = 1u; inv = false; break;
                case MCOND_GE: case MCOND_CS: case MCOND_PL: rot = 1u; inv = true;  break;
                case MCOND_GT: case MCOND_HI: rot = 2u; inv = false; break;
                case MCOND_LE: case MCOND_LS: rot = 2u; inv = true;  break;
                case MCOND_EQ:                rot = 3u; inv = false; break;
                case MCOND_NE:                rot = 3u; inv = true;  break;
                case MCOND_VS: case MCOND_P:  rot = 4u; inv = false; break;
                case MCOND_VC: case MCOND_NP: rot = 4u; inv = true;  break;
            }
            fprintf(out, "\tmfcr %u\n", rd);
            fprintf(out, "\trlwinm %u, %u, %u, 31, 31\n", rd, rd, rot);
            if (inv) fprintf(out, "\txori %u, %u, 1\n", rd, rd);
            return;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                    fputs("\tlwsync\n", out);
                    break;
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    fputs("\tsync\n", out);
                    break;
            }
            return;

        case MI_PPC_ATOMIC_RMW: {
            unsigned rd  = gp_num(ins->ops[0].u.preg);
            unsigned ptr = gp_num(ins->ops[1].u.preg);
            unsigned val = gp_num(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            fputs("\tsync\n", out);
            if (ins->width == 8u || ins->width == 4u) {
                const char *ldx = (ins->width == 8u) ? "ldarx" : "lwarx";
                const char *stx = (ins->width == 8u) ? "stdcx." : "stwcx.";
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", ldx, rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd 0, %u, %u\n", rd, val);  break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubf 0, %u, %u\n", val, rd); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand 0, %u, %u\n", rd, val);  break;
                    case PIR_RMW_OR:   fprintf(out, "\tor 0, %u, %u\n", rd, val);   break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor 0, %u, %u\n", rd, val);  break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmr 0, %u\n", val);           break;
                }
                fprintf(out, "\t%s 0, 0, %u\n", stx, ptr);
                fprintf(out, "\tbne- %sARM_%u\n", lp, seq);
                fputs("\tisync\n", out);
            } else {
                /* Little-endian sub-word (1B/2B) atomic RMW via aligned-word lwarx/stwcx.
                 * Bit shift = (ptr & offmask) * 8 (NO XOR because PPC64LE is Little-Endian!). */
                unsigned wmask   = (ins->width == 1u) ? 255u : 65535u;
                unsigned offmask = (ins->width == 1u) ? 3u : 2u;
                fprintf(out, "\tmr 0, %u\n", ptr);
                fprintf(out, "\tclrrdi 11, 0, 2\n");
                fprintf(out, "\tandi. 12, 0, %u\n", offmask);
                fprintf(out, "\tslwi 12, 12, 3\n");
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", rd);
                fprintf(out, "\tsrw 0, %u, 12\n", rd);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd 0, 0, %u\n", val);  break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubf 0, %u, 0\n", val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand 0, 0, %u\n", val);  break;
                    case PIR_RMW_OR:   fprintf(out, "\tor 0, 0, %u\n", val);   break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor 0, 0, %u\n", val);  break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmr 0, %u\n", val);      break;
                }
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fprintf(out, "\tsrw 0, 0, 12\n");
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fprintf(out, "\tstwcx. 0, 0, 11\n");
                fprintf(out, "\tbne- %sARM_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tsrw %u, %u, 12\n", rd, rd);
                fprintf(out, "\tandi. %u, %u, %u\n", rd, rd, wmask);
            }
            return;
        }

        case MI_PPC_ATOMIC_CAS: {
            unsigned r_old = gp_num(ins->ops[0].u.preg);
            unsigned r_ok  = gp_num(ins->ops[1].u.preg);
            unsigned ptr   = gp_num(ins->ops[2].u.preg);
            unsigned exp   = gp_num(ins->ops[3].u.preg);
            unsigned des   = gp_num(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_seq++;

            fputs("\tsync\n", out);
            if (ins->width == 8u || ins->width == 4u) {
                const char *ldx = (ins->width == 8u) ? "ldarx" : "lwarx";
                const char *stx = (ins->width == 8u) ? "stdcx." : "stwcx.";
                const char *cmp = (ins->width == 8u) ? "cmpd" : "cmpw";
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", ldx, r_old, ptr);
                fprintf(out, "\t%s 0, %u, %u\n", cmp, r_old, exp);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", stx, des, ptr);
                fprintf(out, "\tbne- %sCAS_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tli %u, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tli %u, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                unsigned wmask   = (ins->width == 1u) ? 255u : 65535u;
                unsigned offmask = (ins->width == 1u) ? 3u : 2u;
                fprintf(out, "\tmr 0, %u\n", ptr);
                fprintf(out, "\tclrrdi 11, 0, 2\n");
                fprintf(out, "\tandi. 12, 0, %u\n", offmask);
                fprintf(out, "\tslwi 12, 12, 3\n");
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", r_old);
                fprintf(out, "\tsrw 0, %u, 12\n", r_old);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tandi. %u, %u, %u\n", r_ok, exp, wmask);
                fprintf(out, "\tcmpw 0, 0, %u\n", r_ok);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\txor 0, 0, %u\n", des);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", r_old);
                fprintf(out, "\tstwcx. 0, 0, 11\n");
                fprintf(out, "\tbne- %sCAS_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tsrw %u, %u, 12\n", r_old, r_old);
                fprintf(out, "\tandi. %u, %u, %u\n", r_old, r_old, wmask);
                fprintf(out, "\tli %u, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tmr %u, 0\n", r_old);
                fprintf(out, "\tli %u, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            }
            return;
        }

        case MI_PPC_FMR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tfmr %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_LOAD_IMM_FP: {
            unsigned fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (ins->width == 4u) {
                uint32_t cid = add_f32_const(ctx, (uint32_t)bits);
                fprintf(out, "\taddis 12, 2, %sFS%u_%u@toc@ha\n", lp, mf->fn_index, cid);
                fprintf(out, "\tlfs %u, %sFS%u_%u@toc@l(12)\n", fd, lp, mf->fn_index, cid);
            } else {
                uint32_t cid = add_f64_const(ctx, bits);
                fprintf(out, "\taddis 12, 2, %sFD%u_%u@toc@ha\n", lp, mf->fn_index, cid);
                fprintf(out, "\tlfd %u, %sFD%u_%u@toc@l(12)\n", fd, lp, mf->fn_index, cid);
            }
            return;
        }

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV: {
            const char *mn = (ins->op == MI_PPC_FADD) ? (ins->width == 4u ? "fadds" : "fadd")
                           : (ins->op == MI_PPC_FSUB) ? (ins->width == 4u ? "fsubs" : "fsub")
                           : (ins->op == MI_PPC_FMUL) ? (ins->width == 4u ? "fmuls" : "fmul")
                                                      : (ins->width == 4u ? "fdivs" : "fdiv");
            fprintf(out, "\t%s %u, %u, %u\n", mn,
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
            return;
        }

        case MI_PPC_FNEG:
            fprintf(out, "\tfneg %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FABS:
            fprintf(out, "\tfabs %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FSQRT:
            fprintf(out, "\t%s %u, %u\n", ins->width == 4u ? "fsqrts" : "fsqrt",
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FRSP:
            fprintf(out, "\tfrsp %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FCMPU:
            fprintf(out, "\tfcmpu 0, %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FCTIWZ:
            /* POWER8 FP<->INT conversion & direct move sub-ops via aux_id:
             * 0: fcfid   1: fcfids  2: fcfidu  3: fcfidus
             * 4: fctidz  5: fctiduz 6: mtfprd  7: mffprd */
            switch (ins->aux_id) {
                case 0u: fprintf(out, "\tfcfid %u, %u\n",   fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 1u: fprintf(out, "\tfcfids %u, %u\n",  fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 2u: fprintf(out, "\tfcfidu %u, %u\n",  fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 3u: fprintf(out, "\tfcfidus %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 4u: fprintf(out, "\tfctidz %u, %u\n",  fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 5u: fprintf(out, "\tfctiduz %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                case 6u: fprintf(out, "\tmtfprd %u, %u\n",  fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg)); break;
                case 7u: fprintf(out, "\tmffprd %u, %u\n",  gp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
                default: fprintf(out, "\tfctiwz %u, %u\n",  fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)); break;
            }
            return;

        case MI_PPC_B:
            fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_PPC_BC:
            emit_bc(ctx, mf, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return;

        case MI_PPC_CALL: {
            char abuf[64];
            ppc64_prepare_op_sym(ctx, ins->ops[0].u.sym.name, abuf, sizeof(abuf));
            fputs("\tbl ", out);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputs("\n\tnop\n", out);
            return;
        }

        case MI_PPC_CALL_IND:
            /* ELFv2 indirect call: save TOC at 24(r1), pass GEP in r12, bctrl, restore TOC */
            fputs("\tstd 2, 24(1)\n", out);
            if (gp_num(ins->ops[0].u.preg) != 12u) {
                fprintf(out, "\tmr 12, %u\n", gp_num(ins->ops[0].u.preg));
            }
            fputs("\tmtctr 12\n", out);
            fputs("\tbctrl\n", out);
            fputs("\tld 2, 24(1)\n", out);
            return;

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            unsigned rv = gp_num(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            if (jt->min_val == 0) {
                fprintf(out, "\tmr 11, %u\n", rv);
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                fprintf(out, "\taddi 11, %u, %" PRId64 "\n", rv, -jt->min_val);
            } else {
                emit_li64(out, 12u, jt->min_val);
                fprintf(out, "\tsubf 11, 12, %u\n", rv);
            }
            if (jt->num_entries <= 65535u) {
                fprintf(out, "\tcmpldi 0, 11, %u\n", jt->num_entries);
            } else {
                emit_li64(out, 12u, (int64_t)jt->num_entries);
                fputs("\tcmpld 0, 11, 12\n", out);
            }
            emit_bc(ctx, mf, MCOND_GE, def_b);
            fprintf(out, "\taddis 12, 2, %sJT%u_%u@toc@ha\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddi 12, 12, %sJT%u_%u@toc@l\n", lp, mf->fn_index, jt_id);
            fputs("\tsldi 11, 11, 2\n", out);
            fputs("\tlwax 11, 12, 11\n", out);
            fputs("\tadd 11, 12, 11\n", out);
            fputs("\tmtctr 11\n", out);
            fputs("\tbctr\n", out);
            return;
        }

        case MI_PPC_RET:
            fputs("\tblr\n", out);
            return;

        case MI_PPC_TRAP:
            fputs("\ttw 31, 0, 0\n", out);
            return;

        default:
            pir_asm_unexpected_op("ppc64", ins->op);
    }
}

static uint32_t ppc64_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS) return 26u;
    if (ins->op == MI_PPC_ATOMIC_RMW) return 24u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 18u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_CALL_IND) return 5u;
    if (ins->op == MI_PPC_SETCC) return 3u;
    if (ins->op == MI_PPC_SYM_ADDR || ins->op == MI_PPC_TLS_ADDR ||
        ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_LD ||
        ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

static bool ppc64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    ctx->f32_pool.len = 0u;
    ctx->f64_pool.len = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 6000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "@", ppc64_needs_sym_quote);

    /* ELFv2 Global Entry Point (GEP) -> Local Entry Point (LEP) for TOC pointer r2 */
    fprintf(out, "%sGEP%u:\n", lp, mf->fn_index);
    fprintf(out, "\taddis 2, 12, .TOC.-%sGEP%u@ha\n", lp, mf->fn_index);
    fprintf(out, "\taddi 2, 2, .TOC.-%sGEP%u@l\n", lp, mf->fn_index);
    fprintf(out, "%sLEP%u:\n", lp, mf->fn_index);
    fputs("\t.localentry ", out);
    ppc64_emit_sym(out, target, mf->pir_fn->name);
    fprintf(out, ", %sLEP%u-%sGEP%u\n", lp, mf->fn_index, lp, mf->fn_index);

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
            if (ins->op == MI_PPC_B && j + 1u == blk->insts.len &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
        }
    }

    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, ppc64_needs_sym_quote);

    if (ctx->f32_pool.len > 0u) {
        fputs("\t.section .rodata\n", out);
        fputs("\t.p2align 2\n", out);
        for (uint32_t i = 0u; i < ctx->f32_pool.len; ++i) {
            fprintf(out, "%sFS%u_%u:\n", lp, mf->fn_index, i);
            fprintf(out, "\t.long 0x%" PRIx32 "\n", ctx->f32_pool.data[i]);
        }
        fputc('\n', out);
    }
    if (ctx->f64_pool.len > 0u) {
        fputs("\t.section .rodata\n", out);
        fputs("\t.p2align 3\n", out);
        for (uint32_t i = 0u; i < ctx->f64_pool.len; ++i) {
            fprintf(out, "%sFD%u_%u:\n", lp, mf->fn_index, i);
            fprintf(out, "\t.quad 0x%" PRIx64 "\n", ctx->f64_pool.data[i]);
        }
        fputc('\n', out);
    }

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool ppc64_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, ppc64_needs_sym_quote);
}

static bool ppc64_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)em->ctx;
    PIR_VEC_FREE(&ctx->f32_pool);
    PIR_VEC_FREE(&ctx->f64_pool);
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_ppc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)calloc(1u, sizeof(Ppc64AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = ppc64_emit_header;
    em->emit_function      = ppc64_emit_function;
    em->emit_globals       = ppc64_emit_globals;
    em->emit_module_footer = ppc64_emit_footer;
}

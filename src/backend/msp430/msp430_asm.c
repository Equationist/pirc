/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) ELF Assembly Emitter.
 *
 * Emits standard MSP430 assembly syntax (`op src, dst`) compatible with
 * LLVM-MC (clang --target=msp430-unknown-elf) and GNU binutils msp430-elf-as.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    uint32_t        local_seq;
} MspAsmCtx;

static bool msp_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'r' || name[0] == 'R') && name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 15) return true;
    }
    static const char *const RESERVED[] = {
        "pc", "PC", "sp", "SP", "sr", "SR", "cg", "CG", "cg1", "CG1", "cg2", "CG2"
    };
    for (size_t i = 0u; i < sizeof(RESERVED) / sizeof(RESERVED[0]); ++i) {
        if (strcmp(name, RESERVED[i]) == 0) return true;
    }
    return false;
}

static const char *rname(MPReg r) {
    static const char *const N[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"
    };
    return N[(uint32_t)r & 15u];
}

static MPReg pick_tmp(MPReg a, MPReg b, MPReg c) {
    static const MPReg CANDS[4] = { MSP_R11, MSP_R10, MSP_R9, MSP_R12 };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (CANDS[i] != a && CANDS[i] != b && CANDS[i] != c) return CANDS[i];
    }
    return MSP_R11;
}

static uint32_t redir_blk(const MspAsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_cmp_jcc(FILE *out, MspAsmCtx *ctx, MPReg lhs, MPReg rhs, MCond cc,
                         const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    /* MSP430 `cmp src, dst` computes `dst - src`:
     *   EQ: cmp rhs, lhs -> jeq / inv jne
     *   NE: cmp rhs, lhs -> jne / inv jeq
     *   LT: cmp rhs, lhs -> jl  / inv jge
     *   GE: cmp rhs, lhs -> jge / inv jl
     *   GT: cmp lhs, rhs -> jl  / inv jge  (rhs < lhs)
     *   LE: cmp lhs, rhs -> jge / inv jl   (rhs >= lhs)
     *   CC: cmp rhs, lhs -> jlo / inv jhs
     *   CS: cmp rhs, lhs -> jhs / inv jlo
     *   HI: cmp lhs, rhs -> jlo / inv jhs  (rhs <u lhs)
     *   LS: cmp lhs, rhs -> jhs / inv jlo  (rhs >=u lhs)
     */
    static const char *const INV_J[16] = {
        [MCOND_EQ] = "jne", [MCOND_NE] = "jeq", [MCOND_LT] = "jge", [MCOND_GE] = "jl",
        [MCOND_GT] = "jge", [MCOND_LE] = "jl",  [MCOND_CC] = "jhs", [MCOND_CS] = "jlo",
        [MCOND_HI] = "jhs", [MCOND_LS] = "jlo"
    };
    bool swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
    const char *inv_j = ((unsigned)cc < 16u && INV_J[(unsigned)cc]) ? INV_J[(unsigned)cc] : "jne";
    uint32_t seq = ctx->local_seq++;
    if (swap) fprintf(out, "\tcmp %s, %s\n", rname(lhs), rname(rhs));
    else      fprintf(out, "\tcmp %s, %s\n", rname(rhs), rname(lhs));
    fprintf(out, "\t%s %sj_%u\n", inv_j, lp, seq);
    fprintf(out, "\tbr #%sF%u_B%u\n", lp, fn_idx, tgt_blk);
    fprintf(out, "%sj_%u:\n", lp, seq);
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    MspAsmCtx *ctx = (MspAsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            uint16_t v = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
            fprintf(out, "\tmov #%u, %s\n", (unsigned)v, rname(ins->ops[0].u.preg));
            return;
        }

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", rname(s), rname(d));
            return;
        }

        case MI_AVR_SYM_ADDR: {
            const char *d = rname(ins->ops[0].u.preg);
            int64_t off = ins->ops[1].u.sym.offset;
            fputs("\tmov #", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, msp_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fprintf(out, ", %s\n", d);
            return;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\tmov.b %d(%s), %s\n", (int)disp, rname(b), rname(d));
            } else if (ins->aux_width == 1u) {
                /* Unaligned 16-bit load: lo = [b+disp], hi = [b+disp+1], d = lo | (hi << 8). */
                MPReg t = pick_tmp(d, b, MREG_NONE);
                fprintf(out, "\tmov.b %d(%s), %s\n", (int)(disp + 1), rname(b), rname(t));
                fprintf(out, "\tswpb %s\n", rname(t));
                fprintf(out, "\tmov.b %d(%s), %s\n", (int)disp, rname(b), rname(d));
                fprintf(out, "\tbis %s, %s\n", rname(t), rname(d));
            } else {
                fprintf(out, "\tmov %d(%s), %s\n", (int)disp, rname(b), rname(d));
            }
            return;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\tmov.b %s, %d(%s)\n", rname(s), (int)disp, rname(b));
            } else if (ins->aux_width == 1u) {
                /* Unaligned 16-bit store: [b+disp] = lo(s), [b+disp+1] = hi(s). */
                MPReg t = pick_tmp(s, b, MREG_NONE);
                fprintf(out, "\tmov.b %s, %d(%s)\n", rname(s), (int)disp, rname(b));
                fprintf(out, "\tmov %s, %s\n", rname(s), rname(t));
                fprintf(out, "\tswpb %s\n", rname(t));
                fprintf(out, "\tmov.b %s, %d(%s)\n", rname(t), (int)(disp + 1), rname(b));
            } else {
                fprintf(out, "\tmov %s, %d(%s)\n", rname(s), (int)disp, rname(b));
            }
            return;
        }

        case MI_AVR_PUSH:
            fprintf(out, "\tpush %s\n", rname(ins->ops[0].u.preg));
            return;

        case MI_AVR_POP:
            fprintf(out, "\tpop %s\n", rname(ins->ops[0].u.preg));
            return;

        case MI_AVR_IN_SP:
            fprintf(out, "\tmov r1, %s\n", rname(ins->ops[0].u.preg));
            return;

        case MI_AVR_OUT_SP:
            fprintf(out, "\tmov %s, r1\n", rname(ins->ops[0].u.preg));
            return;

        case MI_AVR_ADJ_SP: {
            int32_t d = (int32_t)ins->ops[0].u.imm;
            if (d > 0)      fprintf(out, "\tadd #%d, r1\n", d);
            else if (d < 0) fprintf(out, "\tsub #%d, r1\n", -d);
            return;
        }

        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *mn = (ins->op == MI_AVR_ADD) ? "add"
                           : (ins->op == MI_AVR_SUB) ? "sub"
                           : (ins->op == MI_AVR_AND) ? "and"
                           : (ins->op == MI_AVR_OR)  ? "bis" : "xor";
            if (d == a) {
                fprintf(out, "\t%s %s, %s\n", mn, rname(b), rname(d));
            } else if (d == b && ins->op != MI_AVR_SUB) {
                fprintf(out, "\t%s %s, %s\n", mn, rname(a), rname(d));
            } else if (d == b) {
                /* d = a - d */
                MPReg t = pick_tmp(d, a, MREG_NONE);
                fprintf(out, "\tmov %s, %s\n", rname(d), rname(t));
                fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                fprintf(out, "\tsub %s, %s\n", rname(t), rname(d));
            } else {
                fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                fprintf(out, "\t%s %s, %s\n", mn, rname(b), rname(d));
            }
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            int16_t imm = (int16_t)ins->ops[2].u.imm;
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            if (imm > 0)      fprintf(out, "\tadd #%d, %s\n", (int)imm, rname(d));
            else if (imm < 0) fprintf(out, "\tsub #%u, %s\n", (unsigned)(uint16_t)(-(int32_t)imm), rname(d));
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
            const char *mn = (ins->op == MI_AVR_ANDI) ? "and"
                           : (ins->op == MI_AVR_ORI)  ? "bis" : "xor";
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            fprintf(out, "\t%s #%u, %s\n", mn, (unsigned)imm, rname(d));
            return;
        }

        case MI_AVR_MUL: {
            /* Inline 16x16->16 shift-add multiply: dst = lhs * rhs (early-clobber dst). */
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg ta = pick_tmp(d, b, MREG_NONE);
            MPReg tb = pick_tmp(d, ta, MREG_NONE);
            uint32_t seq = ctx->local_seq++;
            /* Copy (a, b) into (ta, tb) safely even if a==tb or b==ta. */
            if (ta == a && tb == b) {
                /* already in place */
            } else if (tb == a) {
                fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                fprintf(out, "\tmov %s, %s\n", rname(b), rname(tb));
                fprintf(out, "\tmov %s, %s\n", rname(d), rname(ta));
            } else {
                if (ta != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(ta));
                if (tb != b) fprintf(out, "\tmov %s, %s\n", rname(b), rname(tb));
            }
            fprintf(out, "\tmov #0, %s\n", rname(d));
            fprintf(out, "%smul_%u:\n", lp, seq);
            fprintf(out, "\tbit #1, %s\n", rname(tb));
            fprintf(out, "\tjz %smul_s_%u\n", lp, seq);
            fprintf(out, "\tadd %s, %s\n", rname(ta), rname(d));
            fprintf(out, "%smul_s_%u:\n", lp, seq);
            fprintf(out, "\trla %s\n", rname(ta));
            fprintf(out, "\tclrc\n\trrc %s\n", rname(tb));
            fprintf(out, "\tjnz %smul_%u\n", lp, seq);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            /* 16x16->32 multiply (signed or unsigned): (dlo, dhi) = lhs * rhs. */
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            uint32_t seq = ctx->local_seq++;
            /* Save r12..r15? Better: push lhs & rhs onto stack so we have r9/r10/r11 + dlo/dhi free! */
            fprintf(out, "\tpush %s\n", rname(lhs));
            fprintf(out, "\tpush %s\n", rname(rhs));
            /* Stack: 0(r1) = rhs (multiplier), 2(r1) = lhs (multiplicand lo),
             * allocate 2 more bytes on stack for multiplicand hi (sign-ext or 0), and sign flag. */
            fprintf(out, "\tsub #4, r1\n");
            /* 0(r1) = mul_hi, 2(r1) = sign_neg, 4(r1) = rhs, 6(r1) = lhs */
            fprintf(out, "\tmov #0, 0(r1)\n");
            fprintf(out, "\tmov #0, 2(r1)\n");
            if (ins->is_signed) {
                fprintf(out, "\tcmp #0, 6(r1)\n");
                fprintf(out, "\tjge %smw_p1_%u\n", lp, seq);
                fprintf(out, "\tinv 6(r1)\n\tinc 6(r1)\n\txor #1, 2(r1)\n");
                fprintf(out, "%smw_p1_%u:\n", lp, seq);
                fprintf(out, "\tcmp #0, 4(r1)\n");
                fprintf(out, "\tjge %smw_p2_%u\n", lp, seq);
                fprintf(out, "\tinv 4(r1)\n\tinc 4(r1)\n\txor #1, 2(r1)\n");
                fprintf(out, "%smw_p2_%u:\n", lp, seq);
            }
            fprintf(out, "\tmov #0, %s\n", rname(dlo));
            fprintf(out, "\tmov #0, %s\n", rname(dhi));
            fprintf(out, "%smw_lp_%u:\n", lp, seq);
            fprintf(out, "\tbit #1, 4(r1)\n");
            fprintf(out, "\tjz %smw_sk_%u\n", lp, seq);
            fprintf(out, "\tadd 6(r1), %s\n", rname(dlo));
            fprintf(out, "\taddc 0(r1), %s\n", rname(dhi));
            fprintf(out, "%smw_sk_%u:\n", lp, seq);
            fprintf(out, "\trla 6(r1)\n");
            fprintf(out, "\trlc 0(r1)\n");
            fprintf(out, "\tclrc\n\trrc 4(r1)\n");
            fprintf(out, "\tjnz %smw_lp_%u\n", lp, seq);
            if (ins->is_signed) {
                fprintf(out, "\tcmp #0, 2(r1)\n");
                fprintf(out, "\tjeq %smw_dn_%u\n", lp, seq);
                fprintf(out, "\tinv %s\n\tinv %s\n\tadd #1, %s\n\taddc #0, %s\n",
                        rname(dlo), rname(dhi), rname(dlo), rname(dhi));
                fprintf(out, "%smw_dn_%u:\n", lp, seq);
            }
            fprintf(out, "\tadd #8, r1\n");
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & 15u;
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            if (ins->op == MI_AVR_SHRI && s >= 8u) {
                fprintf(out, "\tswpb %s\n\tand #255, %s\n", rname(d), rname(d));
                s -= 8u;
            } else if (ins->op == MI_AVR_SHLI && s >= 8u) {
                fprintf(out, "\tswpb %s\n\tand #65280, %s\n", rname(d), rname(d));
                s -= 8u;
            } else if (ins->op == MI_AVR_SARI && s >= 8u) {
                fprintf(out, "\tswpb %s\n\tsxt %s\n", rname(d), rname(d));
                s -= 8u;
            }
            for (uint32_t k = 0u; k < s; ++k) {
                if (ins->op == MI_AVR_SHLI)      fprintf(out, "\trla %s\n", rname(d));
                else if (ins->op == MI_AVR_SHRI) fprintf(out, "\tclrc\n\trrc %s\n", rname(d));
                else                             fprintf(out, "\trra %s\n", rname(d));
            }
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            MPReg tc = pick_tmp(d, a, MREG_NONE);
            uint32_t seq = ctx->local_seq++;
            if (tc != cnt) fprintf(out, "\tmov %s, %s\n", rname(cnt), rname(tc));
            if (d != a)    fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            fprintf(out, "\tand #15, %s\n", rname(tc));
            fprintf(out, "\tjz %ssh_dn_%u\n", lp, seq);
            fprintf(out, "%ssh_lp_%u:\n", lp, seq);
            if (ins->op == MI_AVR_SHL)      fprintf(out, "\trla %s\n", rname(d));
            else if (ins->op == MI_AVR_SHR) fprintf(out, "\tclrc\n\trrc %s\n", rname(d));
            else                            fprintf(out, "\trra %s\n", rname(d));
            fprintf(out, "\tdec %s\n", rname(tc));
            fprintf(out, "\tjnz %ssh_lp_%u\n", lp, seq);
            fprintf(out, "%ssh_dn_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            fprintf(out, "\tsxt %s\n", rname(d));
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            fprintf(out, "\tand #255, %s\n", rname(d));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg, rhs = ins->ops[2].u.preg;
            MCond cc = ins->ops[3].u.cond;
            bool swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
            const char *j_true = "jeq";
            switch (cc) {
                case MCOND_EQ: j_true = "jeq"; break;
                case MCOND_NE: j_true = "jne"; break;
                case MCOND_LT: j_true = "jl";  break;
                case MCOND_GE: j_true = "jge"; break;
                case MCOND_GT: j_true = "jl";  break;
                case MCOND_LE: j_true = "jge"; break;
                case MCOND_CC: j_true = "jlo"; break;
                case MCOND_CS: j_true = "jhs"; break;
                case MCOND_HI: j_true = "jlo"; break;
                case MCOND_LS: j_true = "jhs"; break;
                case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                case MCOND_P:  case MCOND_NP:
                    j_true = "jeq";
                    break;
            }
            uint32_t seq = ctx->local_seq++;
            if (swap) fprintf(out, "\tcmp %s, %s\n", rname(lhs), rname(rhs));
            else      fprintf(out, "\tcmp %s, %s\n", rname(rhs), rname(lhs));
            fprintf(out, "\tmov #1, %s\n", rname(d));
            fprintf(out, "\t%s %scm_%u\n", j_true, lp, seq);
            fprintf(out, "\tmov #0, %s\n", rname(d));
            fprintf(out, "%scm_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\tcmp #0, %s\n", rname(cond));
            fprintf(out, "\tjeq %ssel_f_%u\n", lp, seq);
            if (d != tv) fprintf(out, "\tmov %s, %s\n", rname(tv), rname(d));
            fprintf(out, "\tjmp %ssel_d_%u\n", lp, seq);
            fprintf(out, "%ssel_f_%u:\n", lp, seq);
            if (d != fv) fprintf(out, "\tmov %s, %s\n", rname(fv), rname(d));
            fprintf(out, "%ssel_d_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tdint\n\tnop\n\tmov%s 0(%s), %s\n\teint\n", suf, rname(p), rname(d));
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tdint\n\tnop\n\tmov%s %s, 0(%s)\n\teint\n", suf, rname(v), rname(p));
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            MPReg nv = pick_tmp(d, p, v);
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tdint\n\tnop\n");
            fprintf(out, "\tmov%s 0(%s), %s\n", suf, rname(p), rname(d));
            if ((PirRmwOp)ins->aux_id == PIR_RMW_XCHG) {
                fprintf(out, "\tmov %s, %s\n", rname(v), rname(nv));
            } else {
                const char *mn = ((PirRmwOp)ins->aux_id == PIR_RMW_ADD) ? "add"
                               : ((PirRmwOp)ins->aux_id == PIR_RMW_SUB) ? "sub"
                               : ((PirRmwOp)ins->aux_id == PIR_RMW_AND) ? "and"
                               : ((PirRmwOp)ins->aux_id == PIR_RMW_OR)  ? "bis" : "xor";
                fprintf(out, "\tmov %s, %s\n", rname(d), rname(nv));
                fprintf(out, "\t%s %s, %s\n", mn, rname(v), rname(nv));
            }
            fprintf(out, "\tmov%s %s, 0(%s)\n\teint\n", suf, rname(nv), rname(p));
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\tdint\n\tnop\n");
            fprintf(out, "\tmov%s 0(%s), %s\n", suf, rname(p), rname(d_old));
            fprintf(out, "\tcmp %s, %s\n", rname(exp), rname(d_old));
            fprintf(out, "\tjne %scas_f_%u\n", lp, seq);
            fprintf(out, "\tmov%s %s, 0(%s)\n", suf, rname(des), rname(p));
            fprintf(out, "\tmov #1, %s\n", rname(d_ok));
            fprintf(out, "\tjmp %scas_d_%u\n", lp, seq);
            fprintf(out, "%scas_f_%u:\n", lp, seq);
            fprintf(out, "\tmov #0, %s\n", rname(d_ok));
            fprintf(out, "%scas_d_%u:\n", lp, seq);
            fprintf(out, "\teint\n");
            return;
        }

        case MI_AVR_JMP:
            fprintf(out, "\tbr #%sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            uint32_t seq = ctx->local_seq++;
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            fprintf(out, "\tcmp #0, %s\n", rname(ins->ops[0].u.preg));
            fprintf(out, "\t%s %sbr_%u\n", (ins->op == MI_AVR_BR_NZ) ? "jeq" : "jne", lp, seq);
            fprintf(out, "\tbr #%sF%u_B%u\n", lp, mf->fn_index, tb);
            fprintf(out, "%sbr_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_BR_CMP:
            emit_cmp_jcc(out, ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                         ins->ops[2].u.cond, lp, mf->fn_index,
                         redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_AVR_CALL:
            fputs("\tcall #", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, msp_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_AVR_ICALL:
            fprintf(out, "\tcall %s\n", rname(ins->ops[0].u.preg));
            return;

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            uint32_t seq = ctx->local_seq++;
            MPReg t = pick_tmp(idx, MREG_NONE, MREG_NONE);
            fprintf(out, "\tcmp #%u, %s\n", jt->num_entries, rname(idx));
            fprintf(out, "\tjlo %ssw_%u\n", lp, seq);
            fprintf(out, "\tbr #%sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "%ssw_%u:\n", lp, seq);
            fprintf(out, "\tmov %s, %s\n", rname(idx), rname(t));
            fprintf(out, "\tadd %s, %s\n", rname(t), rname(t));
            fprintf(out, "\tmov %sF%u_JT%u(%s), r0\n", lp, mf->fn_index, jtid, rname(t));
            fprintf(out, "\t.p2align 1\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_AVR_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_AVR_TRAP:
            /* Illegal 16-bit opcode 0x0000 -> caught by MSP430 simulator/trap handler (exit 132). */
            fprintf(out, "\t.word 0x0000\n");
            return;

        default:
            pir_asm_unexpected_op("msp430", ins->op);
    }
}

static bool msp_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    MspAsmCtx *ctx = (MspAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, msp_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, msp_needs_sym_quote);
    fputs(", @function\n\t.p2align 1\n", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, msp_needs_sym_quote);
    fputs(":\n", out);

    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_AVR_JMP, false, emit_inst, ctx);

    fputs("\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, msp_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, msp_needs_sym_quote);
    fputs("\n\n", out);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_msp430_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    MspAsmCtx *ctx = (MspAsmCtx *)calloc(1u, sizeof(MspAsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, msp_needs_sym_quote, msp_emit_function);
    ctx->base.header_prefix = "; Generated by pirc (TI MSP430 16-bit)\n";
}

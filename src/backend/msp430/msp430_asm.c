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
    const uint32_t *blk_off;
    uint32_t        cur_blk;
    uint32_t        local_seq;
} MspAsmCtx;

static bool msp_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'r' || name[0] == 'R') && name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 15) return true;
    }
    static const char *const RESERVED[] = { "pc", "sp", "sr", "cg", "cg1", "cg2" };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static const char *rname(MPReg r) {
    static const char *const N[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"
    };
    return N[(uint32_t)r & 15u];
}

static MPReg pick_tmp(MPReg a, MPReg b, MPReg c) {
    static const MPReg CANDS[3] = { MSP_R11, MSP_R10, MSP_R9 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (CANDS[i] != a && CANDS[i] != b && CANDS[i] != c) return CANDS[i];
    }
    return MREG_NONE;
}

static uint32_t redir_blk(const MspAsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

/* Format 16-bit immediate: use CG2 #-1 for 0xFFFF (2 bytes instead of 4 bytes). */
static void emit_imm16(FILE *out, uint16_t v) {
    if (v == 0xFFFFu) fputs("#-1", out);
    else              fprintf(out, "#%u", (unsigned)v);
}

/* Format load source operand: @Rn (2 bytes) when disp == 0, else disp(Rn) (4 bytes).
 * NEVER use this for store destinations (MSP430 dst mode only supports disp(Rn)). */
static void emit_load_src(FILE *out, MPReg base, int16_t disp) {
    if (disp == 0 && base != MSP_PC && base != MSP_SR && base != MSP_CG) {
        fprintf(out, "@%s", rname(base));
    } else {
        fprintf(out, "%d(%s)", (int)disp, rname(base));
    }
}

static bool msp_can_short_jump(const MspAsmCtx *ctx, uint32_t tgt_blk) {
    if (!ctx->blk_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_off[tgt_blk] - ctx->blk_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_off[ctx->cur_blk + 1u] - ctx->blk_off[tgt_blk];
    }
    return dist <= 980u;
}

static void emit_jump_blk(FILE *out, const MspAsmCtx *ctx, const char *lp,
                          uint32_t fn_idx, uint32_t tgt_blk) {
    if (msp_can_short_jump(ctx, tgt_blk)) {
        fprintf(out, "\tjmp %sF%u_B%u\n", lp, fn_idx, tgt_blk);
    } else {
        fprintf(out, "\tbr #%sF%u_B%u\n", lp, fn_idx, tgt_blk);
    }
}

static void emit_cond_jump_blk(FILE *out, MspAsmCtx *ctx, const char *true_j, const char *inv_j,
                               const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    if (msp_can_short_jump(ctx, tgt_blk)) {
        fprintf(out, "\t%s %sF%u_B%u\n", true_j, lp, fn_idx, tgt_blk);
    } else {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\t%s %sj_%u\n", inv_j, lp, seq);
        fprintf(out, "\tbr #%sF%u_B%u\n", lp, fn_idx, tgt_blk);
        fprintf(out, "%sj_%u:\n", lp, seq);
    }
}

typedef enum {
    MSP_CMP_IMM_NORMAL = 0,
    MSP_CMP_IMM_ALWAYS_TRUE,
    MSP_CMP_IMM_ALWAYS_FALSE
} MspCmpImmKind;

/* Prepare MSP430 `cmp #imm, lhs` (which computes `lhs - imm`) for `lhs <cc> imm`.
 * Transforms GT/LE/HI/LS to GE/LT/CS/CC on (imm + 1) when no overflow, or folds boundary cases. */
static MspCmpImmKind msp_prepare_cmp_imm(MCond cc, uint16_t imm, uint16_t *out_imm,
                                         const char **out_true_j, const char **out_inv_j) {
    *out_imm    = imm;
    *out_true_j = "jeq";
    *out_inv_j  = "jne";
    switch (cc) {
        case MCOND_EQ:
            *out_true_j = "jeq"; *out_inv_j = "jne";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_NE:
            *out_true_j = "jne"; *out_inv_j = "jeq";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LT:
            if (imm == 0x8000u) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_true_j = "jl";  *out_inv_j = "jge";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_GE:
            if (imm == 0x8000u) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_true_j = "jge"; *out_inv_j = "jl";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_GT:
            if (imm == 0x7FFFu) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = "jge"; *out_inv_j = "jl";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LE:
            if (imm == 0x7FFFu) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = "jl";  *out_inv_j = "jge";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_true_j = "jlo"; *out_inv_j = "jhs";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_true_j = "jhs"; *out_inv_j = "jlo";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_HI:
            if (imm == 0xFFFFu) return MSP_CMP_IMM_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_imm = 0u;
                *out_true_j = "jne"; *out_inv_j = "jeq";
                return MSP_CMP_IMM_NORMAL;
            }
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = "jhs"; *out_inv_j = "jlo";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LS:
            if (imm == 0xFFFFu) return MSP_CMP_IMM_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_imm = 0u;
                *out_true_j = "jeq"; *out_inv_j = "jne";
                return MSP_CMP_IMM_NORMAL;
            }
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = "jlo"; *out_inv_j = "jhs";
            return MSP_CMP_IMM_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return MSP_CMP_IMM_NORMAL;
    }
    return MSP_CMP_IMM_NORMAL;
}

static void emit_cmp_imm(FILE *out, MPReg lhs, uint16_t cmp_imm) {
    if (cmp_imm == 0u) {
        fprintf(out, "\ttst %s\n", rname(lhs));
    } else {
        fputs("\tcmp ", out);
        emit_imm16(out, cmp_imm);
        fprintf(out, ", %s\n", rname(lhs));
    }
}

static void emit_cmp_jcc(FILE *out, MspAsmCtx *ctx, MPReg lhs, const MOperand *rhs_op, MCond cc,
                         const char *lp, uint32_t fn_idx, uint32_t tgt_blk) {
    if (rhs_op->kind == MOP_IMM) {
        uint16_t cmp_imm = 0u;
        const char *true_j = "jeq", *inv_j = "jne";
        MspCmpImmKind k = msp_prepare_cmp_imm(cc, (uint16_t)(rhs_op->u.imm & 0xFFFF),
                                              &cmp_imm, &true_j, &inv_j);
        if (k == MSP_CMP_IMM_ALWAYS_FALSE) return;
        if (k == MSP_CMP_IMM_ALWAYS_TRUE) {
            emit_jump_blk(out, ctx, lp, fn_idx, tgt_blk);
            return;
        }
        emit_cmp_imm(out, lhs, cmp_imm);
        emit_cond_jump_blk(out, ctx, true_j, inv_j, lp, fn_idx, tgt_blk);
        return;
    }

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
    static const char *const TRUE_J[16] = {
        [MCOND_EQ] = "jeq", [MCOND_NE] = "jne", [MCOND_LT] = "jl",  [MCOND_GE] = "jge",
        [MCOND_GT] = "jl",  [MCOND_LE] = "jge", [MCOND_CC] = "jlo", [MCOND_CS] = "jhs",
        [MCOND_HI] = "jlo", [MCOND_LS] = "jhs"
    };
    static const char *const INV_J[16] = {
        [MCOND_EQ] = "jne", [MCOND_NE] = "jeq", [MCOND_LT] = "jge", [MCOND_GE] = "jl",
        [MCOND_GT] = "jge", [MCOND_LE] = "jl",  [MCOND_CC] = "jhs", [MCOND_CS] = "jlo",
        [MCOND_HI] = "jhs", [MCOND_LS] = "jlo"
    };
    MPReg rhs = rhs_op->u.preg;
    bool swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
    const char *true_j = ((unsigned)cc < 16u && TRUE_J[(unsigned)cc]) ? TRUE_J[(unsigned)cc] : "jeq";
    const char *inv_j  = ((unsigned)cc < 16u && INV_J[(unsigned)cc])  ? INV_J[(unsigned)cc]  : "jne";
    if (swap) fprintf(out, "\tcmp %s, %s\n", rname(lhs), rname(rhs));
    else      fprintf(out, "\tcmp %s, %s\n", rname(rhs), rname(lhs));
    emit_cond_jump_blk(out, ctx, true_j, inv_j, lp, fn_idx, tgt_blk);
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
            if (v == 0u) {
                fprintf(out, "\tclr %s\n", rname(ins->ops[0].u.preg));
            } else {
                fputs("\tmov ", out);
                emit_imm16(out, v);
                fprintf(out, ", %s\n", rname(ins->ops[0].u.preg));
            }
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
                fputs("\tmov.b ", out);
                emit_load_src(out, b, disp);
                fprintf(out, ", %s\n", rname(d));
            } else if (ins->aux_width == 1u) {
                /* Unaligned 16-bit load: lo = [b+disp], hi = [b+disp+1], d = lo | (hi << 8). */
                MPReg t = pick_tmp(d, b, MREG_NONE);
                int16_t disp_hi = (int16_t)(disp + 1);
                fputs("\tmov.b ", out);
                emit_load_src(out, b, disp_hi);
                fprintf(out, ", %s\n", rname(t));
                fprintf(out, "\tswpb %s\n", rname(t));
                fputs("\tmov.b ", out);
                emit_load_src(out, b, disp);
                fprintf(out, ", %s\n", rname(d));
                fprintf(out, "\tbis %s, %s\n", rname(t), rname(d));
            } else {
                fputs("\tmov ", out);
                emit_load_src(out, b, disp);
                fprintf(out, ", %s\n", rname(d));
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
                int16_t disp_hi = (int16_t)(disp + 1);
                fprintf(out, "\tmov.b %s, %d(%s)\n", rname(s), (int)disp, rname(b));
                fprintf(out, "\tmov %s, %s\n", rname(s), rname(t));
                fprintf(out, "\tswpb %s\n", rname(t));
                fprintf(out, "\tmov.b %s, %d(%s)\n", rname(t), (int)disp_hi, rname(b));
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
            if (d == 1)       fprintf(out, "\tinc r1\n");
            else if (d == 2)  fprintf(out, "\tincd r1\n");
            else if (d == -1) fprintf(out, "\tdec r1\n");
            else if (d == -2) fprintf(out, "\tdecd r1\n");
            else if (d > 0)   fprintf(out, "\tadd #%d, r1\n", d);
            else if (d < 0)   fprintf(out, "\tsub #%d, r1\n", -d);
            return;
        }

        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->op == MI_AVR_SUB && a == b) {
                fprintf(out, "\tclr %s\n", rname(d));
                return;
            }
            if (ins->op == MI_AVR_XOR && a == b) {
                fprintf(out, "\tclr %s\n", rname(d));
                return;
            }
            if (ins->op == MI_AVR_ADD && d == a && a == b) {
                fprintf(out, "\trla %s\n", rname(d));
                return;
            }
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
            if (imm == 1)       fprintf(out, "\tinc %s\n", rname(d));
            else if (imm == 2)  fprintf(out, "\tincd %s\n", rname(d));
            else if (imm == -1) fprintf(out, "\tdec %s\n", rname(d));
            else if (imm == -2) fprintf(out, "\tdecd %s\n", rname(d));
            else if (imm > 0)   fprintf(out, "\tadd #%d, %s\n", (int)imm, rname(d));
            else if (imm < 0)   fprintf(out, "\tsub #%u, %s\n", (unsigned)(uint16_t)(-(int32_t)imm), rname(d));
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
            if (ins->op == MI_AVR_ANDI && imm == 0u) {
                fprintf(out, "\tclr %s\n", rname(d));
                return;
            }
            if (ins->op == MI_AVR_ANDI && imm == 0xFFu) {
                /* mov.b rA, rD zero-extends low byte in 1 cycle / 2 bytes! */
                fprintf(out, "\tmov.b %s, %s\n", rname(a), rname(d));
                return;
            }
            if (ins->op == MI_AVR_ORI && imm == 0xFFFFu) {
                fprintf(out, "\tmov #-1, %s\n", rname(d));
                return;
            }
            if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
            if ((ins->op == MI_AVR_ANDI && imm == 0xFFFFu) ||
                ((ins->op == MI_AVR_ORI || ins->op == MI_AVR_XORI) && imm == 0u)) {
                return;
            }
            if (ins->op == MI_AVR_ANDI) {
                uint16_t nimm = (uint16_t)~imm;
                if (nimm == 1u || nimm == 2u || nimm == 4u || nimm == 8u) {
                    fprintf(out, "\tbic #%u, %s\n", (unsigned)nimm, rname(d));
                    return;
                }
            }
            if (ins->op == MI_AVR_XORI && imm == 0xFFFFu) {
                fprintf(out, "\tinv %s\n", rname(d));
                return;
            }
            const char *mn = (ins->op == MI_AVR_ANDI) ? "and"
                           : (ins->op == MI_AVR_ORI)  ? "bis" : "xor";
            fprintf(out, "\t%s ", mn);
            emit_imm16(out, imm);
            fprintf(out, ", %s\n", rname(d));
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
            if (s == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    /* Sign-bit broadcast: rla -> C=bit15; subc d,d -> ~mask; inv d -> mask (3 cyc!). */
                    fprintf(out, "\trla %s\n\tsubc %s, %s\n\tinv %s\n",
                            rname(d), rname(d), rname(d), rname(d));
                    return;
                }
                if (ins->op == MI_AVR_SHRI) {
                    /* Logical bit-15 extract: rla -> C=bit15; clr d (preserves C); adc d -> C (3 cyc!). */
                    fprintf(out, "\trla %s\n\tclr %s\n\tadc %s\n",
                            rname(d), rname(d), rname(d));
                    return;
                }
                if (ins->op == MI_AVR_SHLI) {
                    /* (d & 1) << 15: rrc -> C=bit0; clr d (preserves C); rrc d -> C<<15 (3 cyc!). */
                    fprintf(out, "\trrc %s\n\tclr %s\n\trrc %s\n",
                            rname(d), rname(d), rname(d));
                    return;
                }
            }
            if (ins->op == MI_AVR_SHRI && s >= 8u) {
                fprintf(out, "\tswpb %s\n\tmov.b %s, %s\n", rname(d), rname(d), rname(d));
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

        case MI_AVR_FSHR16I: {
            /* d = (a >> k) | (b << (16 - k)), with ops[1]=b (hi), ops[2]=a (lo), ops[3]=k (1..15). */
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg, a = ins->ops[2].u.preg;
            uint32_t k = (uint32_t)ins->ops[3].u.imm & 15u;
            if (k == 8u && d == a && d == b) {
                fprintf(out, "\tswpb %s\n", rname(d));
                return;
            }
            /* Always save/restore temp register t so neither callee-saved r9/r10 nor
             * regalloc's intra-block spill-slot cache in r9/r10/r11 is clobbered. */
            MPReg t = pick_tmp(d, a, b);
            if (t == MREG_NONE) t = MSP_R12;
            fprintf(out, "\tpush %s\n", rname(t));
            if (k == 8u) {
                fprintf(out, "\tmov.b %s, %s\n\tswpb %s\n", rname(b), rname(t), rname(t));
                if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                fprintf(out, "\tswpb %s\n\tmov.b %s, %s\n\tbis %s, %s\n",
                        rname(d), rname(d), rname(d), rname(t), rname(d));
            } else if (k >= 1u && k <= 4u) {
                fprintf(out, "\tmov %s, %s\n", rname(b), rname(t));
                if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                for (uint32_t i = 0u; i < k; ++i) {
                    fprintf(out, "\trrc %s\n\trrc %s\n", rname(t), rname(d));
                }
            } else if (k >= 12u && k <= 15u) {
                uint32_t s = 16u - k;
                fprintf(out, "\tmov %s, %s\n", rname(a), rname(t));
                if (d != b) fprintf(out, "\tmov %s, %s\n", rname(b), rname(d));
                for (uint32_t i = 0u; i < s; ++i) {
                    fprintf(out, "\trla %s\n\trlc %s\n", rname(t), rname(d));
                }
            } else if (k >= 5u && k <= 7u) {
                uint32_t s = 8u - k;
                if (d == a && d == b) {
                    fprintf(out, "\tmov %s, %s\n\tswpb %s\n\tswpb %s\n",
                            rname(a), rname(t), rname(t), rname(d));
                } else {
                    bool push_a = (d == a);
                    if (push_a) fprintf(out, "\tpush %s\n", rname(d));
                    fprintf(out, "\tmov.b %s, %s\n\tswpb %s\n", rname(b), rname(t), rname(t));
                    if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                    fprintf(out, "\tswpb %s\n\tmov.b %s, %s\n\tbis %s, %s\n",
                            rname(d), rname(d), rname(d), rname(t), rname(d));
                    if (push_a) fprintf(out, "\tpop %s\n\tswpb %s\n", rname(t), rname(t));
                    else        fprintf(out, "\tmov %s, %s\n\tswpb %s\n", rname(a), rname(t), rname(t));
                }
                for (uint32_t i = 0u; i < s; ++i) {
                    fprintf(out, "\trla %s\n\trlc %s\n", rname(t), rname(d));
                }
            } else {
                /* 9 <= k <= 11 */
                uint32_t r = k - 8u;
                if (d == a && d == b) {
                    fprintf(out, "\tmov %s, %s\n\tswpb %s\n\tswpb %s\n",
                            rname(b), rname(t), rname(t), rname(d));
                } else {
                    bool push_b = (d == b);
                    if (push_b) fprintf(out, "\tpush %s\n", rname(d));
                    fprintf(out, "\tmov.b %s, %s\n\tswpb %s\n", rname(b), rname(t), rname(t));
                    if (d != a) fprintf(out, "\tmov %s, %s\n", rname(a), rname(d));
                    fprintf(out, "\tswpb %s\n\tmov.b %s, %s\n\tbis %s, %s\n",
                            rname(d), rname(d), rname(d), rname(t), rname(d));
                    if (push_b) fprintf(out, "\tpop %s\n\tswpb %s\n", rname(t), rname(t));
                    else        fprintf(out, "\tmov %s, %s\n\tswpb %s\n", rname(b), rname(t), rname(t));
                }
                for (uint32_t i = 0u; i < r; ++i) {
                    fprintf(out, "\trrc %s\n\trrc %s\n", rname(t), rname(d));
                }
            }
            fprintf(out, "\tpop %s\n", rname(t));
            return;
        }

        case MI_AVR_ADD_CY: {
            MPReg d = ins->ops[0].u.preg, h0 = ins->ops[1].u.preg;
            MPReg ca = ins->ops[2].u.preg, cb = ins->ops[3].u.preg;
            fprintf(out, "\tcmp %s, %s\n", rname(cb), rname(ca));
            if (d != h0) fprintf(out, "\tmov %s, %s\n", rname(h0), rname(d));
            if (ins->is_signed) {
                /* subc #0, d computes d - (1 - C) = d - (ca <u cb) in 1 cycle! */
                fprintf(out, "\tsubc #0, %s\n", rname(d));
            } else {
                uint32_t seq = ctx->local_seq++;
                fprintf(out, "\tjhs %sacy_%u\n\tinc %s\n%sacy_%u:\n",
                        lp, seq, rname(d), lp, seq);
            }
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
            fprintf(out, "\tmov.b %s, %s\n", rname(a), rname(d));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            MCond cc = ins->ops[3].u.cond;
            const char *j_true = "jeq";
            uint32_t seq = ctx->local_seq++;
            if (ins->ops[2].kind == MOP_IMM) {
                uint16_t cmp_imm = 0u;
                const char *j_inv = "jne";
                MspCmpImmKind k = msp_prepare_cmp_imm(cc, (uint16_t)(ins->ops[2].u.imm & 0xFFFF),
                                                      &cmp_imm, &j_true, &j_inv);
                (void)j_inv;
                if (k == MSP_CMP_IMM_ALWAYS_FALSE) {
                    fprintf(out, "\tclr %s\n", rname(d));
                    return;
                }
                if (k == MSP_CMP_IMM_ALWAYS_TRUE) {
                    fprintf(out, "\tmov #1, %s\n", rname(d));
                    return;
                }
                if (cmp_imm == 0u && strcmp(j_true, "jl") == 0) {
                    /* Branchless sign-bit test (lhs <s 0): rla -> C=bit15; clr d; adc d (3-4 cyc!). */
                    if (d != lhs) fprintf(out, "\tmov %s, %s\n", rname(lhs), rname(d));
                    fprintf(out, "\trla %s\n\tclr %s\n\tadc %s\n", rname(d), rname(d), rname(d));
                    return;
                }
                emit_cmp_imm(out, lhs, cmp_imm);
            } else {
                MPReg rhs = ins->ops[2].u.preg;
                bool swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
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
                if (swap) fprintf(out, "\tcmp %s, %s\n", rname(lhs), rname(rhs));
                else      fprintf(out, "\tcmp %s, %s\n", rname(rhs), rname(lhs));
            }
            if (strcmp(j_true, "jhs") == 0) {
                /* C == 1 iff condition true; clr preserves C, adc adds C -> 2 cycles, 0 branches! */
                fprintf(out, "\tclr %s\n\tadc %s\n", rname(d), rname(d));
                return;
            }
            if (strcmp(j_true, "jlo") == 0) {
                /* C == 0 iff condition true; subc #0 gives 0xFFFF if C==0 else 0 -> 3 cycles, 0 branches! */
                fprintf(out, "\tclr %s\n\tsubc #0, %s\n\tand #1, %s\n", rname(d), rname(d), rname(d));
                return;
            }
            fprintf(out, "\tmov #1, %s\n", rname(d));
            fprintf(out, "\t%s %scm_%u\n", j_true, lp, seq);
            fprintf(out, "\tclr %s\n", rname(d));
            fprintf(out, "%scm_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return;
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\ttst %s\n", rname(cond));
            if (d == fv) {
                fprintf(out, "\tjeq %ssel_d_%u\n", lp, seq);
                fprintf(out, "\tmov %s, %s\n", rname(tv), rname(d));
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                return;
            }
            if (d == tv) {
                fprintf(out, "\tjne %ssel_d_%u\n", lp, seq);
                fprintf(out, "\tmov %s, %s\n", rname(fv), rname(d));
                fprintf(out, "%ssel_d_%u:\n", lp, seq);
                return;
            }
            fprintf(out, "\tjeq %ssel_f_%u\n", lp, seq);
            fprintf(out, "\tmov %s, %s\n", rname(tv), rname(d));
            fprintf(out, "\tjmp %ssel_d_%u\n", lp, seq);
            fprintf(out, "%ssel_f_%u:\n", lp, seq);
            fprintf(out, "\tmov %s, %s\n", rname(fv), rname(d));
            fprintf(out, "%ssel_d_%u:\n", lp, seq);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tpush r2\n\tdint\n\tnop\n\tmov%s @%s, %s\n\tpop r2\n",
                    suf, rname(p), rname(d));
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tpush r2\n\tdint\n\tnop\n\tmov%s %s, 0(%s)\n\tpop r2\n",
                    suf, rname(v), rname(p));
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            fprintf(out, "\tpush r2\n\tdint\n\tnop\n");
            fprintf(out, "\tmov%s @%s, %s\n", suf, rname(p), rname(d));
            if ((PirRmwOp)ins->aux_id == PIR_RMW_XCHG) {
                fprintf(out, "\tmov%s %s, 0(%s)\n\tpop r2\n", suf, rname(v), rname(p));
                return;
            }
            MPReg nv = pick_tmp(d, p, v);
            bool save_r12 = (nv == MREG_NONE);
            if (save_r12) {
                nv = MSP_R12;
                fprintf(out, "\tpush r12\n");
            }
            fprintf(out, "\tmov %s, %s\n", rname(d), rname(nv));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_ADD:
                    fprintf(out, "\tadd %s, %s\n", rname(v), rname(nv));
                    break;
                case PIR_RMW_SUB:
                    fprintf(out, "\tsub %s, %s\n", rname(v), rname(nv));
                    break;
                case PIR_RMW_AND:
                    fprintf(out, "\tand %s, %s\n", rname(v), rname(nv));
                    break;
                case PIR_RMW_OR:
                    fprintf(out, "\tbis %s, %s\n", rname(v), rname(nv));
                    break;
                case PIR_RMW_XOR:
                    fprintf(out, "\txor %s, %s\n", rname(v), rname(nv));
                    break;
                case PIR_RMW_NAND:
                    fprintf(out, "\tand %s, %s\n\tinv %s\n", rname(v), rname(nv), rname(nv));
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_U: {
                    uint32_t seq = ctx->local_seq++;
                    const char *j_keep = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? "jl"
                                       : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? "jge"
                                       : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? "jlo" : "jhs";
                    fprintf(out, "\tcmp%s %s, %s\n", suf, rname(v), rname(nv));
                    fprintf(out, "\t%s %srmw_%u\n", j_keep, lp, seq);
                    fprintf(out, "\tmov %s, %s\n", rname(v), rname(nv));
                    fprintf(out, "%srmw_%u:\n", lp, seq);
                    break;
                }
                case PIR_RMW_XCHG:
                    fprintf(out, "\tmov %s, %s\n", rname(v), rname(nv));
                    break;
            }
            fprintf(out, "\tmov%s %s, 0(%s)\n", suf, rname(nv), rname(p));
            if (save_r12) {
                fprintf(out, "\tpop r12\n");
            }
            fprintf(out, "\tpop r2\n");
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            const char *suf = (ins->width == 1u) ? ".b" : "";
            uint32_t seq = ctx->local_seq++;
            fprintf(out, "\tpush r2\n\tdint\n\tnop\n");
            fprintf(out, "\tmov%s @%s, %s\n", suf, rname(p), rname(d_old));
            fprintf(out, "\tcmp %s, %s\n", rname(exp), rname(d_old));
            fprintf(out, "\tjne %scas_f_%u\n", lp, seq);
            fprintf(out, "\tmov%s %s, 0(%s)\n", suf, rname(des), rname(p));
            fprintf(out, "\tmov #1, %s\n", rname(d_ok));
            fprintf(out, "\tjmp %scas_d_%u\n", lp, seq);
            fprintf(out, "%scas_f_%u:\n", lp, seq);
            fprintf(out, "\tmov #0, %s\n", rname(d_ok));
            fprintf(out, "%scas_d_%u:\n", lp, seq);
            fprintf(out, "\tpop r2\n");
            return;
        }

        case MI_AVR_JMP:
            emit_jump_blk(out, ctx, lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            fprintf(out, "\ttst %s\n", rname(ins->ops[0].u.preg));
            emit_cond_jump_blk(out, ctx,
                               (ins->op == MI_AVR_BR_NZ) ? "jne" : "jeq",
                               (ins->op == MI_AVR_BR_NZ) ? "jeq" : "jne",
                               lp, mf->fn_index, tb);
            return;
        }

        case MI_AVR_BR_CMP:
            emit_cmp_jcc(out, ctx, ins->ops[0].u.preg, &ins->ops[1],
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
            MPReg t = pick_tmp(idx, MREG_NONE, MREG_NONE);
            fputs("\tcmp ", out);
            emit_imm16(out, (uint16_t)jt->num_entries);
            fprintf(out, ", %s\n", rname(idx));
            emit_cond_jump_blk(out, ctx, "jhs", "jlo", lp, mf->fn_index, def_b);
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

/* Conservative upper-bound byte-size estimate of a single MSP430 MIR instruction. */
static uint32_t msp_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_MOV:
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_ICALL:
        case MI_AVR_RET:
        case MI_AVR_ZEXT8:
        case MI_AVR_TRAP:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ADD:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_SEXT8:
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 4u;
        case MI_AVR_LD:
            return (ins->width == 2u && ins->aux_width == 1u) ? 14u : 4u;
        case MI_AVR_ST:
            return (ins->width == 2u && ins->aux_width == 1u) ? 16u : 4u;
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 6u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_BR_CMP:      return 10u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 14u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SELECT:      return 12u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t s = (uint32_t)ins->ops[2].u.imm & 15u;
            uint32_t b = (ins->ops[0].u.preg != ins->ops[1].u.preg) ? 2u : 0u;
            if (s == 15u) return b + 6u;
            if (s >= 8u) {
                b += (ins->op == MI_AVR_SHLI) ? 6u : 4u;
                s -= 8u;
            }
            b += s * ((ins->op == MI_AVR_SHRI) ? 4u : 2u);
            return b;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 20u;
        case MI_AVR_FSHR16I:     return 40u;
        case MI_AVR_ADD_CY:      return 8u;
        case MI_AVR_MUL:         return 24u;
        case MI_AVR_ATOMIC_CAS:  return 28u;
        case MI_AVR_ATOMIC_RMW:  return 36u;
        case MI_AVR_MUL_WIDE:    return 112u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 22u + nent * 2u;
        }
        default:                 return 16u;
    }
}

static uint16_t msp_asm_inst_reads(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R12) | (1u << MSP_R13) | (1u << MSP_R14) |
                               (1u << MSP_R15) | (1u << MSP_SP));
            break;
        case MI_AVR_RET:
            mask |= 0xF7F2u;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t msp_asm_inst_writes(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R11) | (1u << MSP_R12) | (1u << MSP_R13) |
                               (1u << MSP_R14) | (1u << MSP_R15));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool msp_try_emit_mem_cmp_br(FILE *out, MspAsmCtx *ctx, const MFunc *mf,
                                    const MInst *ld, const MInst *br,
                                    MCond cc, uint32_t tgt_blk, const char *lp) {
    if (ld->op != MI_AVR_LD || ld->width != 2u || ld->aux_width == 1u) return false;
    if (br->op != MI_AVR_BR_CMP || br->ops[1].kind != MOP_PREG) return false;
    MPReg rT = ld->ops[0].u.preg, rB = ld->ops[1].u.preg;
    int16_t disp = (int16_t)ld->ops[2].u.imm;
    MPReg lhs = br->ops[0].u.preg, rhs = br->ops[1].u.preg;
    if (lhs == rhs) return false;

    static const char *const TRUE_J[16] = {
        [MCOND_EQ] = "jeq", [MCOND_NE] = "jne", [MCOND_LT] = "jl",  [MCOND_GE] = "jge",
        [MCOND_GT] = "jl",  [MCOND_LE] = "jge", [MCOND_CC] = "jlo", [MCOND_CS] = "jhs",
        [MCOND_HI] = "jlo", [MCOND_LS] = "jhs"
    };
    static const char *const INV_J[16] = {
        [MCOND_EQ] = "jne", [MCOND_NE] = "jeq", [MCOND_LT] = "jge", [MCOND_GE] = "jl",
        [MCOND_GT] = "jge", [MCOND_LE] = "jl",  [MCOND_CC] = "jhs", [MCOND_CS] = "jlo",
        [MCOND_HI] = "jhs", [MCOND_LS] = "jlo"
    };
    bool swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
    /* Only fold when rT is the SRC operand of `cmp src, dst` (dm == reg -> 2-3 cyc). */
    MPReg cmp_src = swap ? lhs : rhs;
    MPReg cmp_dst = swap ? rhs : lhs;
    if (cmp_src != rT || cmp_dst == rT) return false;

    const char *true_j = ((unsigned)cc < 16u && TRUE_J[(unsigned)cc]) ? TRUE_J[(unsigned)cc] : "jeq";
    const char *inv_j  = ((unsigned)cc < 16u && INV_J[(unsigned)cc])  ? INV_J[(unsigned)cc]  : "jne";
    fputs("\tcmp ", out);
    emit_load_src(out, rB, disp);
    fprintf(out, ", %s\n", rname(cmp_dst));
    emit_cond_jump_blk(out, ctx, true_j, inv_j, lp, mf->fn_index, tgt_blk);
    return true;
}

static bool msp_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    MspAsmCtx *ctx = (MspAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_off) abort();
    uint32_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur_off;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur_off += msp_est_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    blk_off[nb] = cur_off;
    ctx->blk_off = blk_off;

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "@", msp_needs_sym_quote);

    /* Compute inter-block physical register liveness (backward fixed-point over CFG). */
    uint16_t *blk_use = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_def = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_in  = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_out = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    if (!blk_use || !blk_def || !blk_in || !blk_out) abort();
    const uint16_t non_scratch_mask = (uint16_t)(0xFFFFu & ~((1u << MSP_R9) | (1u << MSP_R10) | (1u << MSP_R11)));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            u |= (uint16_t)(msp_asm_inst_reads(ins) & (uint16_t)~d);
            d |= msp_asm_inst_writes(ins);
        }
        blk_use[b] = u;
        blk_def[b] = d;
        blk_in[b]  = u;
    }
    bool live_changed = true;
    while (live_changed) {
        live_changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t out_m = 0u;
            if (blk->succs.len > 0u) {
                for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                    uint32_t sb = blk->succs.data[si];
                    if (sb < nb) out_m |= blk_in[sb];
                }
            } else {
                /* Conservative fallback if a non-terminating block has no recorded succs. */
                bool ends_term = false;
                for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                    MOpcode op = blk->insts.data[j].op;
                    if (op == MI_NOP) continue;
                    ends_term = (op == MI_AVR_RET || op == MI_AVR_TRAP);
                    break;
                }
                if (!ends_term) out_m = non_scratch_mask;
            }
            out_m &= non_scratch_mask;
            uint16_t in_m = (uint16_t)(blk_use[b] | (out_m & (uint16_t)~blk_def[b]));
            if (out_m != blk_out[b] || in_m != blk_in[b]) {
                blk_out[b] = out_m;
                blk_in[b]  = in_m;
                live_changed = true;
            }
        }
    }

    PirDwarfLocState dloc;
    memset(&dloc, 0, sizeof(dloc));

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        if (b > 0u) {
            fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_b = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n == 0u) continue;

        /* Compute exact live_after bitmasks for peephole folding. */
        uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
        if (!live_after) abort();
        uint16_t live = blk_out[b];
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            live = (uint16_t)((live & (uint16_t)~msp_asm_inst_writes(ins)) | msp_asm_inst_reads(ins));
        }

        /* Find last two non-NOP indices for branch inversion / fallthrough elision. */
        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = n; j-- > 0u; ) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (last_idx == UINT32_MAX) last_idx = j;
            else { prev_idx = j; break; }
        }

        bool invert_br = false;
        bool skip_last_jmp = false;
        uint32_t inv_tgt_blk = UINT32_MAX;
        if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_AVR_JMP) {
            uint32_t f_b = redir_blk(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            if (f_b == next_b) {
                skip_last_jmp = true;
            } else if (prev_idx != UINT32_MAX) {
                MOpcode pop = blk->insts.data[prev_idx].op;
                if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
                    uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
                    uint32_t t_b = redir_blk(ctx, blk->insts.data[prev_idx].ops[t_op_idx].u.block_id);
                    if (t_b == next_b) {
                        invert_br = true;
                        inv_tgt_blk = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dloc, ins->loc_idx);

            /* Find next non-NOP instruction (excluding skipped trailing JMP). */
            uint32_t k = j + 1u;
            while (k < n && (blk->insts.data[k].op == MI_NOP || (skip_last_jmp && k == last_idx))) k++;
            const MInst *nxt = (k < n) ? &blk->insts.data[k] : NULL;

            /* Peephole 0: 32-bit ADD/SUB carry-chain fusion:
             *   i0: d_lo = add/sub(a_lo, b_lo)
             *   i1: h0   = add/sub(a_hi, b_hi)
             *   i2: d_hi = add_cy(h0, ca, cb)  (with d_hi == h0 or h0 dead after i2)
             * -> native 2-cycle add+addc / sub+subc! */
            if (nxt && (ins->op == MI_AVR_ADD || ins->op == MI_AVR_SUB) && nxt->op == ins->op) {
                uint32_t k2 = k + 1u;
                while (k2 < n && (blk->insts.data[k2].op == MI_NOP || (skip_last_jmp && k2 == last_idx))) k2++;
                if (k2 < n && blk->insts.data[k2].op == MI_AVR_ADD_CY) {
                    const MInst *i2 = &blk->insts.data[k2];
                    MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                    MPReg h0   = nxt->ops[0].u.preg, a_hi = nxt->ops[1].u.preg, b_hi = nxt->ops[2].u.preg;
                    MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                    MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                    bool h0_ok = (d_hi == h0) ||
                                 ((live_after[k2] & (uint16_t)(1u << ((uint32_t)h0 & 15u))) == 0u);
                    if (ins->op == MI_AVR_ADD && !i2->is_signed && h0_2 == h0 && h0_ok &&
                        ca == d_lo && (cb == a_lo || cb == b_lo) && cb != d_lo &&
                        h0 != ca && h0 != cb &&
                        d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                        if (d_lo == a_lo) {
                            fprintf(out, "\tadd %s, %s\n", rname(b_lo), rname(d_lo));
                        } else if (d_lo == b_lo) {
                            fprintf(out, "\tadd %s, %s\n", rname(a_lo), rname(d_lo));
                        } else {
                            fprintf(out, "\tmov %s, %s\n\tadd %s, %s\n",
                                    rname(a_lo), rname(d_lo), rname(b_lo), rname(d_lo));
                        }
                        if (d_hi == a_hi) {
                            fprintf(out, "\taddc %s, %s\n", rname(b_hi), rname(d_hi));
                        } else if (d_hi == b_hi) {
                            fprintf(out, "\taddc %s, %s\n", rname(a_hi), rname(d_hi));
                        } else {
                            fprintf(out, "\tmov %s, %s\n\taddc %s, %s\n",
                                    rname(a_hi), rname(d_hi), rname(b_hi), rname(d_hi));
                        }
                        j = k2;
                        continue;
                    }
                    if (ins->op == MI_AVR_SUB && i2->is_signed && h0_2 == h0 && h0_ok &&
                        ca == a_lo && cb == b_lo && a_lo != b_lo &&
                        d_lo != a_lo && d_lo != b_lo &&
                        h0 != a_lo && h0 != b_lo &&
                        d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                        bool need_sub_t = (d_hi == b_hi && d_hi != a_hi);
                        MPReg sub_t = need_sub_t ? pick_tmp(d_hi, a_hi, MREG_NONE) : MSP_R11;
                        bool sub_t_ok = !need_sub_t ||
                                        (sub_t != MREG_NONE &&
                                         (sub_t == MSP_R11 ||
                                          (mf->used_callee_gp_mask & (1u << sub_t)) != 0u));
                        if (sub_t_ok) {
                            if (d_lo != a_lo) {
                                fprintf(out, "\tmov %s, %s\n", rname(a_lo), rname(d_lo));
                            }
                            fprintf(out, "\tsub %s, %s\n", rname(b_lo), rname(d_lo));
                            if (d_hi == a_hi) {
                                fprintf(out, "\tsubc %s, %s\n", rname(b_hi), rname(d_hi));
                            } else if (d_hi != b_hi) {
                                fprintf(out, "\tmov %s, %s\n\tsubc %s, %s\n",
                                        rname(a_hi), rname(d_hi), rname(b_hi), rname(d_hi));
                            } else {
                                fprintf(out, "\tmov %s, %s\n\tmov %s, %s\n\tsubc %s, %s\n",
                                        rname(d_hi), rname(sub_t), rname(a_hi), rname(d_hi),
                                        rname(sub_t), rname(d_hi));
                            }
                            j = k2;
                            continue;
                        }
                    }
                }
            }

            /* Peephole 1: LD(w=2, aligned, rT, disp(rB)) + ALU(rD, ...) with rT dead:
             *   - if rD == other: fold memory directly into Format I ALU src (`op disp(rB), rD`)!
             *   - if rD != a && rD != b: load directly into rD (`mov disp(rB), rD; op other, rD`)! */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                (nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_SUB || nxt->op == MI_AVR_AND ||
                 nxt->op == MI_AVR_OR  || nxt->op == MI_AVR_XOR)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                int16_t disp = (int16_t)ins->ops[2].u.imm;
                MPReg d = nxt->ops[0].u.preg, a = nxt->ops[1].u.preg, b_r = nxt->ops[2].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                const char *mn = (nxt->op == MI_AVR_ADD) ? "add"
                               : (nxt->op == MI_AVR_SUB) ? "sub"
                               : (nxt->op == MI_AVR_AND) ? "and"
                               : (nxt->op == MI_AVR_OR)  ? "bis" : "xor";
                if (rT_dead && ((d == a && b_r == rT && d != rT) ||
                                (nxt->op != MI_AVR_SUB && d == b_r && a == rT && d != rT))) {
                    fprintf(out, "\t%s ", mn);
                    emit_load_src(out, rB, disp);
                    fprintf(out, ", %s\n", rname(d));
                    j = k;
                    continue;
                }
                if (rT_dead && d != a && d != b_r) {
                    if (a == rT && b_r != rT) {
                        fputs("\tmov ", out);
                        emit_load_src(out, rB, disp);
                        fprintf(out, ", %s\n\t%s %s, %s\n", rname(d), mn, rname(b_r), rname(d));
                        j = k;
                        continue;
                    }
                    if (nxt->op != MI_AVR_SUB && b_r == rT && a != rT) {
                        fputs("\tmov ", out);
                        emit_load_src(out, rB, disp);
                        fprintf(out, ", %s\n\t%s %s, %s\n", rname(d), mn, rname(a), rname(d));
                        j = k;
                        continue;
                    }
                }
            }

            /* Peephole 1b: LD(w=2, aligned, rT, disp(rB)) + unary/imm op(rD, rT, ...) with rT dead ->
             * load directly into rD and run the op in-place on rD (eliminates `mov rT, rD`)! */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                (nxt->op == MI_AVR_ADDI || nxt->op == MI_AVR_ANDI || nxt->op == MI_AVR_ORI ||
                 nxt->op == MI_AVR_XORI || nxt->op == MI_AVR_SHLI || nxt->op == MI_AVR_SHRI ||
                 nxt->op == MI_AVR_SARI || nxt->op == MI_AVR_SEXT8)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                int16_t disp = (int16_t)ins->ops[2].u.imm;
                MPReg d = nxt->ops[0].u.preg, a = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                if (rT_dead && a == rT && d != rT) {
                    fputs("\tmov ", out);
                    emit_load_src(out, rB, disp);
                    fprintf(out, ", %s\n", rname(d));
                    MInst in_place = *nxt;
                    in_place.ops[1].u.preg = d;
                    emit_inst(ctx, mf, &in_place);
                    j = k;
                    continue;
                }
            }

            /* Peephole 2: LD(w=2, aligned, rT, disp(rB)) + BR_CMP(rD, rT) with rT dead -> cmp disp(rB), rD + jcc. */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                nxt->op == MI_AVR_BR_CMP && nxt->ops[1].kind == MOP_PREG) {
                MPReg rT = ins->ops[0].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                if (rT_dead) {
                    MCond cc = nxt->ops[2].u.cond;
                    uint32_t tb = redir_blk(ctx, nxt->ops[3].u.block_id);
                    if (invert_br && k == prev_idx) {
                        cc = pir_asm_invert_cond(cc);
                        tb = inv_tgt_blk;
                    }
                    if (msp_try_emit_mem_cmp_br(out, ctx, mf, ins, nxt, cc, tb, lp)) {
                        j = k;
                        continue;
                    }
                }
            }

            /* Peephole 3: LD(disp=0, aligned, rD, @rP) + ADDI(rP, rP, w) -> mov(.b) @rP+, rD. */
            if (nxt && ins->op == MI_AVR_LD && (ins->width == 1u || ins->aux_width != 1u) &&
                ins->ops[2].u.imm == 0 && nxt->op == MI_AVR_ADDI) {
                MPReg rD = ins->ops[0].u.preg, rP = ins->ops[1].u.preg;
                if (rD != rP && rP != MSP_PC && rP != MSP_SP && rP != MSP_SR && rP != MSP_CG &&
                    nxt->ops[0].u.preg == rP && nxt->ops[1].u.preg == rP &&
                    (int16_t)nxt->ops[2].u.imm == (int16_t)ins->width) {
                    fprintf(out, "\tmov%s @%s+, %s\n",
                            (ins->width == 1u) ? ".b" : "", rname(rP), rname(rD));
                    j = k;
                    continue;
                }
            }

            /* Peephole 4: LI(rT, imm) + ST(aligned, rT, disp(rB)) with rT dead -> mov(.b) #imm, disp(rB). */
            if (nxt && ins->op == MI_AVR_LI && nxt->op == MI_AVR_ST &&
                (nxt->width == 1u || nxt->aux_width != 1u)) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    uint16_t iv = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
                    int16_t disp = (int16_t)nxt->ops[2].u.imm;
                    fprintf(out, "\tmov%s ", (nxt->width == 1u) ? ".b" : "");
                    if (nxt->width == 1u) {
                        uint8_t iv8 = (uint8_t)(iv & 0xFFu);
                        if (iv8 == 0xFFu) fputs("#-1", out);
                        else              fprintf(out, "#%u", (unsigned)iv8);
                    } else {
                        emit_imm16(out, iv);
                    }
                    fprintf(out, ", %d(%s)\n", (int)disp, rname(st_b));
                    j = k;
                    continue;
                }
            }

            /* Handle inverted conditional branch before elided JMP. */
            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    emit_cmp_jcc(out, ctx, ins->ops[0].u.preg, &ins->ops[1],
                                 pir_asm_invert_cond(ins->ops[2].u.cond),
                                 lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    fprintf(out, "\ttst %s\n", rname(ins->ops[0].u.preg));
                    emit_cond_jump_blk(out, ctx,
                                       (ins->op == MI_AVR_BR_NZ) ? "jeq" : "jne",
                                       (ins->op == MI_AVR_BR_NZ) ? "jne" : "jeq",
                                       lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
            }

            emit_inst(ctx, mf, ins);
        }
        free(live_after);
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, msp_needs_sym_quote);

    ctx->blk_redir = NULL;
    ctx->blk_off   = NULL;
    free(blk_use);
    free(blk_def);
    free(blk_in);
    free(blk_out);
    free(blk_off);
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

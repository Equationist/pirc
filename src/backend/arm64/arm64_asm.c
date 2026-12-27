/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

/* =========================================================================
 * ARM64 UAL Assembly Emitter (Mach-O Primary + Linux ELF Secondary)
 * ========================================================================= */

typedef struct {
    PirAsmBaseCtx      base;
    uint32_t           local_seq; /* Unique counter for LL/SC loop labels */
    const uint32_t    *blk_redir; /* Empty jump-only trampoline redirection */
    const uint64_t    *blk_est_start;
    const uint64_t    *blk_est_end;
    uint32_t           cur_blk;
    uint32_t           nblks;
    bool               need_branch_relax; /* Relax 19-bit b.cond/cbz/cbnz when fn > 512 KiB */
    bool               need_tbz_relax;    /* Force relax all 14-bit tbz/tbnz when fn > 512 KiB */
    bool               use_jt16;          /* Emit 16-bit scaled jump tables (ldrsh + .short) */
    bool               need_uw_tbl;
    bool               had_error;
    PIR_VEC(uint32_t)  uw_lpads;  /* Landing-pad IDs for --unwind=table LSDA */
} A64AsmCtx;

static bool a64_asm_should_relax_tbz(const A64AsmCtx *ctx, uint32_t dst_blk) {
    if (ctx->need_tbz_relax || ctx->need_branch_relax) return true;
    if (!ctx->blk_est_start || !ctx->blk_est_end ||
        ctx->cur_blk >= ctx->nblks || dst_blk >= ctx->nblks) {
        return true;
    }
    uint64_t dist = (dst_blk > ctx->cur_blk)
        ? (ctx->blk_est_start[dst_blk] - ctx->blk_est_start[ctx->cur_blk])
        : (ctx->blk_est_end[ctx->cur_blk] - ctx->blk_est_start[dst_blk]);
    return dist >= 7000u;
}

static uint32_t redir_blk(const A64AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static bool a64_needs_sym_quote(const char *s) {
    if (!s || !s[0]) return true;
    static const char *const RESERVED[] = {
        "sp", "wsp", "xzr", "wzr", "lr", "fp", "ip0", "ip1",
        "zt0", "vg", "ffr", "nzcv", "fpcr", "fpsr", "fpmr"
    };
    if (pir_asm_name_in_list(s, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true)) {
        return true;
    }
    unsigned char c = (unsigned char)s[0];
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
    if (c == 'x' || c == 'w' || c == 'v' || c == 'q' || c == 'd' ||
        c == 's' || c == 'h' || c == 'b' || c == 'z' || c == 'p') {
        if (s[1] >= '0' && s[1] <= '9') {
            bool has_dot_suffix = (c == 'v' || c == 'z' || c == 'p');
            uint32_t v = (uint32_t)(s[1] - '0');
            if (s[2] == '\0' || (has_dot_suffix && s[2] == '.')) return true;
            if (s[2] >= '0' && s[2] <= '9' &&
                (s[3] == '\0' || (has_dot_suffix && s[3] == '.'))) {
                v = v * 10u + (uint32_t)(s[2] - '0');
                uint32_t lim = (c == 'p') ? 15u : 31u;
                return v <= lim && s[1] != '0';
            }
        }
    }
    return false;
}

static void a64_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, a64_needs_sym_quote);
}

static const char *a64_op_mnem(MOpcode op) {
    static const char *const TBL[MI_A64_VEXT - MI_A64_MOVZ + 1u] = {
        [MI_A64_ADCS - MI_A64_MOVZ]    = "adcs",   [MI_A64_SBCS - MI_A64_MOVZ]    = "sbcs",
        [MI_A64_ADC - MI_A64_MOVZ]     = "adc",    [MI_A64_SBC - MI_A64_MOVZ]     = "sbc",
        [MI_A64_ADD_RR - MI_A64_MOVZ]  = "add",    [MI_A64_ADDS_RR - MI_A64_MOVZ] = "adds",
        [MI_A64_SUB_RR - MI_A64_MOVZ]  = "sub",    [MI_A64_SUBS_RR - MI_A64_MOVZ] = "subs",
        [MI_A64_MUL - MI_A64_MOVZ]     = "mul",    [MI_A64_SDIV - MI_A64_MOVZ]    = "sdiv",
        [MI_A64_UDIV - MI_A64_MOVZ]    = "udiv",   [MI_A64_AND_RR - MI_A64_MOVZ]  = "and",
        [MI_A64_ORR_RR - MI_A64_MOVZ]  = "orr",    [MI_A64_EOR_RR - MI_A64_MOVZ]  = "eor",
        [MI_A64_LSL_RR - MI_A64_MOVZ]  = "lslv",   [MI_A64_LSR_RR - MI_A64_MOVZ]  = "lsrv",
        [MI_A64_ASR_RR - MI_A64_MOVZ]  = "asrv",   [MI_A64_ROR_RR - MI_A64_MOVZ]  = "rorv",
        [MI_A64_ADD_RI - MI_A64_MOVZ]  = "add",    [MI_A64_ADDS_RI - MI_A64_MOVZ] = "adds",
        [MI_A64_SUB_RI - MI_A64_MOVZ]  = "sub",    [MI_A64_SUBS_RI - MI_A64_MOVZ] = "subs",
        [MI_A64_LSL_RI - MI_A64_MOVZ]  = "lsl",    [MI_A64_LSR_RI - MI_A64_MOVZ]  = "lsr",
        [MI_A64_ASR_RI - MI_A64_MOVZ]  = "asr",    [MI_A64_ROR_RI - MI_A64_MOVZ]  = "ror",
        [MI_A64_AND_RI - MI_A64_MOVZ]  = "and",    [MI_A64_ORR_RI - MI_A64_MOVZ]  = "orr",
        [MI_A64_EOR_RI - MI_A64_MOVZ]  = "eor",
        [MI_A64_CLZ - MI_A64_MOVZ]     = "clz",    [MI_A64_RBIT - MI_A64_MOVZ]    = "rbit",
        [MI_A64_REV - MI_A64_MOVZ]     = "rev",    [MI_A64_REV16 - MI_A64_MOVZ]   = "rev16",
        [MI_A64_SXTB - MI_A64_MOVZ]    = "sxtb",   [MI_A64_SXTH - MI_A64_MOVZ]    = "sxth",
        [MI_A64_SXTW - MI_A64_MOVZ]    = "sxtw",   [MI_A64_UXTB - MI_A64_MOVZ]    = "uxtb",
        [MI_A64_UXTH - MI_A64_MOVZ]    = "uxth",
        [MI_A64_FADD - MI_A64_MOVZ]    = "fadd",   [MI_A64_FSUB - MI_A64_MOVZ]    = "fsub",
        [MI_A64_FMUL - MI_A64_MOVZ]    = "fmul",   [MI_A64_FDIV - MI_A64_MOVZ]    = "fdiv",
        [MI_A64_FMINNM - MI_A64_MOVZ]  = "fminnm", [MI_A64_FMAXNM - MI_A64_MOVZ]  = "fmaxnm",
        [MI_A64_FNEG - MI_A64_MOVZ]    = "fneg",   [MI_A64_FABS - MI_A64_MOVZ]    = "fabs",
        [MI_A64_FSQRT - MI_A64_MOVZ]   = "fsqrt",  [MI_A64_FRINTM - MI_A64_MOVZ]  = "frintm",
        [MI_A64_FRINTP - MI_A64_MOVZ]  = "frintp", [MI_A64_FRINTZ - MI_A64_MOVZ]  = "frintz",
        [MI_A64_FRINTA - MI_A64_MOVZ]  = "frinta",
        [MI_A64_VADD - MI_A64_MOVZ]    = "add",    [MI_A64_VSUB - MI_A64_MOVZ]    = "sub",
        [MI_A64_VMUL - MI_A64_MOVZ]    = "mul",    [MI_A64_VAND - MI_A64_MOVZ]    = "and",
        [MI_A64_VORR - MI_A64_MOVZ]    = "orr",    [MI_A64_VEOR - MI_A64_MOVZ]    = "eor",
        [MI_A64_VBIT - MI_A64_MOVZ]    = "bit",    [MI_A64_VFADD - MI_A64_MOVZ]   = "fadd",
        [MI_A64_VFSUB - MI_A64_MOVZ]   = "fsub",   [MI_A64_VFMUL - MI_A64_MOVZ]   = "fmul",
        [MI_A64_VFDIV - MI_A64_MOVZ]   = "fdiv",   [MI_A64_VCMEQ - MI_A64_MOVZ]   = "cmeq",
        [MI_A64_VCMGT - MI_A64_MOVZ]   = "cmgt",   [MI_A64_VCMGE - MI_A64_MOVZ]   = "cmge",
        [MI_A64_VCMHI - MI_A64_MOVZ]   = "cmhi",   [MI_A64_VCMHS - MI_A64_MOVZ]   = "cmhs",
        [MI_A64_VFCMEQ - MI_A64_MOVZ]  = "fcmeq",  [MI_A64_VFCMGT - MI_A64_MOVZ]  = "fcmgt",
        [MI_A64_VFCMGE - MI_A64_MOVZ]  = "fcmge",  [MI_A64_VSHL_S - MI_A64_MOVZ]  = "sshl",
        [MI_A64_VSHL_U - MI_A64_MOVZ]  = "ushl",   [MI_A64_VSHL_IMM - MI_A64_MOVZ]   = "shl",
        [MI_A64_VSHR_U_IMM - MI_A64_MOVZ] = "ushr", [MI_A64_VSHR_S_IMM - MI_A64_MOVZ] = "sshr",
        [MI_A64_VMVN - MI_A64_MOVZ]    = "not",
        [MI_A64_VFNEG - MI_A64_MOVZ]   = "fneg",   [MI_A64_VFABS - MI_A64_MOVZ]   = "fabs",
        [MI_A64_VNEG - MI_A64_MOVZ]    = "neg",    [MI_A64_VABS - MI_A64_MOVZ]    = "abs",
        [MI_A64_VSCVTF - MI_A64_MOVZ]  = "scvtf",  [MI_A64_VUCVTF - MI_A64_MOVZ]  = "ucvtf",
        [MI_A64_VFCVTZS - MI_A64_MOVZ] = "fcvtzs", [MI_A64_VFCVTZU - MI_A64_MOVZ] = "fcvtzu",
        [MI_A64_VUQSUB - MI_A64_MOVZ]  = "uqsub",
        [MI_A64_VSMIN - MI_A64_MOVZ]   = "smin",   [MI_A64_VSMAX - MI_A64_MOVZ]   = "smax",
        [MI_A64_VUMIN - MI_A64_MOVZ]   = "umin",   [MI_A64_VUMAX - MI_A64_MOVZ]   = "umax",
        [MI_A64_VREV64 - MI_A64_MOVZ]  = "rev64",  [MI_A64_VEXT - MI_A64_MOVZ]    = "ext",
    };
    return ((unsigned)op >= MI_A64_MOVZ && (unsigned)op <= MI_A64_VEXT)
           ? TBL[(unsigned)op - MI_A64_MOVZ] : "";
}

static const char *cond_str(MCond c) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "eq", [MCOND_NE] = "ne", [MCOND_CS] = "cs", [MCOND_CC] = "cc",
        [MCOND_MI] = "mi", [MCOND_PL] = "pl", [MCOND_VS] = "vs", [MCOND_VC] = "vc",
        [MCOND_HI] = "hi", [MCOND_LS] = "ls", [MCOND_GE] = "ge", [MCOND_LT] = "lt",
        [MCOND_GT] = "gt", [MCOND_LE] = "le", [MCOND_P]  = "vs", [MCOND_NP] = "vc"
    };
    return ((unsigned)c < 16u) ? CC[(unsigned)c] : "eq";
}

static const char *arr_str(MVecArr a) {
    switch (a) {
        case MARR_8B:   return "8b";
        case MARR_4H:   return "4h";
        case MARR_2S:   return "2s";
        case MARR_16B:  return "16b";
        case MARR_8H:   return "8h";
        case MARR_4S:   return "4s";
        case MARR_2D:   return "2d";
        case MARR_NONE:
        case MARR_32B: case MARR_16H: case MARR_8S:  case MARR_4D:
        case MARR_64B: case MARR_32H: case MARR_16S: case MARR_8D:
            return "16b";
    }
    return "16b";
}

static const char *arr_elem_str(MVecArr a) {
    switch (a) {
        case MARR_8B:  case MARR_16B: case MARR_32B: case MARR_64B: return "b";
        case MARR_4H:  case MARR_8H:  case MARR_16H: case MARR_32H: return "h";
        case MARR_2S:  case MARR_4S:  case MARR_8S:  case MARR_16S: return "s";
        case MARR_2D:  case MARR_4D:  case MARR_8D:                 return "d";
        case MARR_NONE:               return "b";
    }
    return "b";
}

static void fmt_gp(char *buf, size_t cap, MPReg p, uint8_t width) {
    if (p == A64_SP) {
        snprintf(buf, cap, "%s", width <= 4u ? "wsp" : "sp");
        return;
    }
    snprintf(buf, cap, "%c%u", width <= 4u ? 'w' : 'x', a64_reg_num(p));
}

static void fmt_gp_zr(char *buf, size_t cap, MPReg p, uint8_t width) {
    if (p == A64_XZR) {
        snprintf(buf, cap, "%s", width <= 4u ? "wzr" : "xzr");
        return;
    }
    fmt_gp(buf, cap, p, width);
}

static void fmt_fp(char *buf, size_t cap, MPReg p, uint8_t width) {
    char c = (width == 1u) ? 'b' : (width == 2u) ? 'h' : (width == 4u) ? 's' : (width == 8u) ? 'd' : 'q';
    snprintf(buf, cap, "%c%u", c, a64_reg_num(p));
}

static void fmt_v(char *buf, size_t cap, MPReg p) {
    snprintf(buf, cap, "v%u", a64_reg_num(p));
}

static void emit_ldr_str(FILE *out, bool is_load, MPReg reg, MPReg base, int64_t off,
                         uint8_t width, bool is_signed, bool is_s64, MAddrMode mode) {
    char rbuf[16], bbuf[16];
    if (a64_is_fp_preg(reg)) fmt_fp(rbuf, sizeof(rbuf), reg, width);
    else fmt_gp_zr(rbuf, sizeof(rbuf), reg,
                   (is_load && is_signed && (width == 4u || is_s64)) ? 8u
                   : (width <= 4u ? 4u : 8u));
    fmt_gp(bbuf, sizeof(bbuf), base, 8u);

    bool indexed = (mode == MADDR_POST_INDEX || mode == MADDR_PRE_INDEX);
    bool use_unscaled = !indexed &&
                        !(off >= 0 && width > 0u && (off % width) == 0 && (off / width) <= 4095);
    const char *mnem = NULL;
    if (is_load) {
        if (a64_is_fp_preg(reg)) {
            mnem = use_unscaled ? "ldur" : "ldr";
        } else if (width == 1u) {
            mnem = is_signed ? (use_unscaled ? "ldursb" : "ldrsb") : (use_unscaled ? "ldurb" : "ldrb");
        } else if (width == 2u) {
            mnem = is_signed ? (use_unscaled ? "ldursh" : "ldrsh") : (use_unscaled ? "ldurh" : "ldrh");
        } else if (width == 4u && is_signed) {
            mnem = use_unscaled ? "ldursw" : "ldrsw";
        } else {
            mnem = use_unscaled ? "ldur" : "ldr";
        }
    } else {
        if (a64_is_fp_preg(reg)) {
            mnem = use_unscaled ? "stur" : "str";
        } else if (width == 1u) {
            mnem = use_unscaled ? "sturb" : "strb";
        } else if (width == 2u) {
            mnem = use_unscaled ? "sturh" : "strh";
        } else {
            mnem = use_unscaled ? "stur" : "str";
        }
    }

    if (mode == MADDR_POST_INDEX) {
        fprintf(out, "\t%s %s, [%s], #%" PRId64 "\n", mnem, rbuf, bbuf, off);
    } else if (mode == MADDR_PRE_INDEX) {
        fprintf(out, "\t%s %s, [%s, #%" PRId64 "]!\n", mnem, rbuf, bbuf, off);
    } else if (off == 0) {
        fprintf(out, "\t%s %s, [%s]\n", mnem, rbuf, bbuf);
    } else {
        fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mnem, rbuf, bbuf, off);
    }
}

static void emit_inst(A64AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    char r0[16], r1[16], r2[16], r3[16];

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_A64_MOVZ:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            if (ins->aux_width == 0u)
                fprintf(out, "\tmovz %s, #%" PRId64 "\n", r0, ins->ops[1].u.imm);
            else
                fprintf(out, "\tmovz %s, #%" PRId64 ", lsl #%u\n", r0, ins->ops[1].u.imm, (unsigned)ins->aux_width);
            return;

        case MI_A64_MOVN:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            if (ins->aux_width == 0u)
                fprintf(out, "\tmovn %s, #%" PRId64 "\n", r0, ins->ops[1].u.imm);
            else
                fprintf(out, "\tmovn %s, #%" PRId64 ", lsl #%u\n", r0, ins->ops[1].u.imm, (unsigned)ins->aux_width);
            return;

        case MI_A64_MOVK:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fprintf(out, "\tmovk %s, #%" PRId64 ", lsl #%u\n", r0, ins->ops[1].u.imm, (unsigned)ins->aux_width);
            return;

        case MI_A64_MOV_RR:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tmov %s, %s\n", r0, r1);
            return;

        case MI_A64_MOV_SP:
            if (ins->aux_id == 3u) {
                /* Linux/generic static frame stack probe: ops[0] = imm bytes. */
                uint64_t bytes = (uint64_t)ins->ops[0].u.imm;
                fprintf(out, "\tmovz x16, #%u\n", (unsigned)(bytes & 0xFFFFu));
                if ((bytes >> 16u) & 0xFFFFu)
                    fprintf(out, "\tmovk x16, #%u, lsl #16\n", (unsigned)((bytes >> 16u) & 0xFFFFu));
                if ((bytes >> 32u) & 0xFFFFu)
                    fprintf(out, "\tmovk x16, #%u, lsl #32\n", (unsigned)((bytes >> 32u) & 0xFFFFu));
                if ((bytes >> 48u) & 0xFFFFu)
                    fprintf(out, "\tmovk x16, #%u, lsl #48\n", (unsigned)((bytes >> 48u) & 0xFFFFu));
                fprintf(out, "1:\n");
                fprintf(out, "\tcmp x16, #4096\n");
                fprintf(out, "\tb.ls 2f\n");
                fprintf(out, "\tsub sp, sp, #4096\n");
                fprintf(out, "\tldr x17, [sp]\n");
                fprintf(out, "\tsub x16, x16, #4096\n");
                fprintf(out, "\tb 1b\n");
                fprintf(out, "2:\n");
                fprintf(out, "\tsub sp, sp, x16\n");
                fprintf(out, "\tldr x17, [sp]\n");
                return;
            }
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmov %s, sp\n", r0);
            } else if (ins->aux_id == 2u) {
                /* Dynamic alloca stack probe: step SP down by 4096B to r0, touching each page. */
                fprintf(out, "\tmov x16, sp\n");
                fprintf(out, "\tcmp x16, %s\n", r0);
                fprintf(out, "\tb.ls 3f\n");
                fprintf(out, "1:\n");
                fprintf(out, "\tsub x16, x16, #4096\n");
                fprintf(out, "\tcmp x16, %s\n", r0);
                fprintf(out, "\tb.ls 2f\n");
                fprintf(out, "\tmov sp, x16\n");
                fprintf(out, "\tldr x17, [sp]\n");
                fprintf(out, "\tb 1b\n");
                fprintf(out, "2:\n");
                fprintf(out, "\tmov sp, %s\n", r0);
                fprintf(out, "\tldr x17, [sp]\n");
                fprintf(out, "3:\n");
                fprintf(out, "\tmov sp, %s\n", r0);
            } else {
                fprintf(out, "\tmov sp, %s\n", r0);
            }
            return;

        case MI_A64_ADCS: case MI_A64_SBCS:
        case MI_A64_ADC:  case MI_A64_SBC: {
            fmt_gp_zr(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_gp_zr(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s\n", a64_op_mnem(ins->op), r0, r1, r2);
            return;
        }

        case MI_A64_EXTR:
            fmt_gp_zr(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_gp_zr(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\textr %s, %s, %s, #%" PRId64 "\n", r0, r1, r2, ins->ops[3].u.imm);
            return;

        case MI_A64_ADD_RR: case MI_A64_ADDS_RR:
        case MI_A64_SUB_RR: case MI_A64_SUBS_RR:
        case MI_A64_MUL:    case MI_A64_SDIV:   case MI_A64_UDIV:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR:
        case MI_A64_ROR_RR: {
            const char *m = a64_op_mnem(ins->op);
            static const char *const SH_STR[7] = { "lsl", "lsl", "lsl", "lsl", "lsr", "asr", "ror" };
            if ((ins->op == MI_A64_SUB_RR || ins->op == MI_A64_SUBS_RR) && ins->aux_id == 1u) {
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
                fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
                if (ins->aux_width != 0u) {
                    const char *sh = (ins->aux_lane2 == 4u || ins->aux_lane2 == 5u)
                                   ? SH_STR[ins->aux_lane2] : "lsl";
                    fprintf(out, "\t%s %s, %s, %s #%u\n",
                            ins->op == MI_A64_SUBS_RR ? "negs" : "neg", r0, r2, sh,
                            (unsigned)ins->aux_width);
                } else {
                    fprintf(out, "\t%s %s, %s\n",
                            ins->op == MI_A64_SUBS_RR ? "negs" : "neg", r0, r2);
                }
                return;
            }
            if (ins->op == MI_A64_ORR_RR && ins->aux_id == 2u && ins->ops[1].u.preg == A64_XZR) {
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
                fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
                if (ins->aux_width != 0u) {
                    const char *sh = (ins->aux_lane2 <= 6u) ? SH_STR[ins->aux_lane2] : "lsl";
                    fprintf(out, "\tmvn %s, %s, %s #%u\n", r0, r2, sh, (unsigned)ins->aux_width);
                } else {
                    fprintf(out, "\tmvn %s, %s\n", r0, r2);
                }
                return;
            }
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            if ((ins->op == MI_A64_ADD_RR || ins->op == MI_A64_SUB_RR) &&
                (ins->aux_lane2 != 0u || ins->aux_width != 0u)) {
                if ((ins->aux_lane2 >= 1u && ins->aux_lane2 <= 3u) || ins->aux_lane2 == 7u) {
                    const char *ext = (ins->aux_lane2 == 1u) ? "uxtw"
                                    : (ins->aux_lane2 == 2u) ? "sxtw"
                                    : (ins->aux_lane2 == 3u) ? "uxtb" : "uxth";
                    fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, 4u);
                    if (ins->aux_width > 0u) {
                        fprintf(out, "\t%s %s, %s, %s, %s #%u\n", m, r0, r1, r2, ext,
                                (unsigned)ins->aux_width);
                    } else {
                        fprintf(out, "\t%s %s, %s, %s, %s\n", m, r0, r1, r2, ext);
                    }
                } else {
                    const char *sh = (ins->aux_lane2 == 4u || ins->aux_lane2 == 5u)
                                   ? SH_STR[ins->aux_lane2] : "lsl";
                    fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
                    fprintf(out, "\t%s %s, %s, %s, %s #%u\n", m, r0, r1, r2, sh,
                            (unsigned)ins->aux_width);
                }
                return;
            }
            if ((ins->op == MI_A64_AND_RR || ins->op == MI_A64_ORR_RR || ins->op == MI_A64_EOR_RR) &&
                (ins->aux_id == 2u || ins->aux_width != 0u)) {
                static const char *const NEG_M[3] = { "bic", "orn", "eon" };
                const char *lm = (ins->aux_id == 2u) ? NEG_M[(unsigned)ins->op - MI_A64_AND_RR] : m;
                fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
                if (ins->aux_width != 0u) {
                    const char *sh = (ins->aux_lane2 <= 6u) ? SH_STR[ins->aux_lane2] : "lsl";
                    fprintf(out, "\t%s %s, %s, %s, %s #%u\n", lm, r0, r1, r2, sh,
                            (unsigned)ins->aux_width);
                } else {
                    fprintf(out, "\t%s %s, %s, %s\n", lm, r0, r1, r2);
                }
                return;
            }
            if ((ins->op == MI_A64_ADDS_RR || ins->op == MI_A64_SUBS_RR) &&
                ins->aux_width != 0u) {
                fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
                fprintf(out, "\t%s %s, %s, %s, lsl #%u\n", m, r0, r1, r2,
                        (unsigned)ins->aux_width);
                return;
            }
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s\n", m, r0, r1, r2);
            return;
        }

        case MI_A64_ADD_RI: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RI: case MI_A64_SUBS_RI: {
            bool is_sub = (ins->op == MI_A64_SUB_RI || ins->op == MI_A64_SUBS_RI);
            bool set_f  = (ins->op == MI_A64_ADDS_RI || ins->op == MI_A64_SUBS_RI);
            int64_t imm = ins->ops[2].u.imm;
            if (imm < 0) is_sub = !is_sub;
            uint64_t u = (imm < 0) ? (0u - (uint64_t)imm) : (uint64_t)imm;
            const char *m = is_sub ? (set_f ? "subs" : "sub") : (set_f ? "adds" : "add");
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            if (u > 0xFFFu && (u & 0xFFFu) == 0u && (u >> 12u) <= 0xFFFu) {
                fprintf(out, "\t%s %s, %s, #%" PRIu64 ", lsl #12\n", m, r0, r1, u >> 12u);
            } else {
                fprintf(out, "\t%s %s, %s, #%" PRIu64 "\n", m, r0, r1, u);
            }
            return;
        }

        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI:
        case MI_A64_ROR_RI:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, #%" PRId64 "\n", a64_op_mnem(ins->op), r0, r1, ins->ops[2].u.imm);
            return;

        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI: {
            uint64_t imm = (ins->width <= 4u)
                         ? ((uint64_t)ins->ops[2].u.imm & 0xFFFFFFFFULL)
                         : (uint64_t)ins->ops[2].u.imm;
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, #0x%" PRIx64 "\n", a64_op_mnem(ins->op), r0, r1, imm);
            return;
        }

        case MI_A64_MADD:
        case MI_A64_MSUB:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fmt_gp_zr(r3, sizeof(r3), ins->ops[3].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s, %s\n",
                    ins->op == MI_A64_MADD ? "madd" : "msub", r0, r1, r2, r3);
            return;

        case MI_A64_SMULL: case MI_A64_UMULL:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 4u);
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, 4u);
            if (ins->op_count == 4u) {
                fmt_gp(r3, sizeof(r3), ins->ops[3].u.preg, 8u);
                fprintf(out, "\t%s %s, %s, %s, %s\n",
                        ins->op == MI_A64_SMULL ? "smaddl" : "umaddl", r0, r1, r2, r3);
            } else {
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->op == MI_A64_SMULL ? "smull" : "umull", r0, r1, r2);
            }
            return;

        case MI_A64_SMULH: case MI_A64_UMULH:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u);
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, 8u);
            fprintf(out, "\t%s %s, %s, %s\n", ins->op == MI_A64_SMULH ? "smulh" : "umulh", r0, r1, r2);
            return;

        case MI_A64_CLZ: case MI_A64_RBIT:
        case MI_A64_REV: case MI_A64_REV16:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s\n", a64_op_mnem(ins->op), r0, r1);
            return;

        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UXTB: case MI_A64_UXTH:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 4u);
            fprintf(out, "\t%s %s, %s\n", a64_op_mnem(ins->op), r0, r1);
            return;

        case MI_A64_CMP_RR:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s\n", ins->aux_id == 1u ? "tst" : "cmp", r0, r1);
            return;

        case MI_A64_CMP_RI: {
            if (ins->aux_id == 1u) {
                uint64_t imm = (ins->width <= 4u)
                             ? ((uint64_t)ins->ops[1].u.imm & 0xFFFFFFFFULL)
                             : (uint64_t)ins->ops[1].u.imm;
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
                fprintf(out, "\ttst %s, #0x%" PRIx64 "\n", r0, imm);
                return;
            }
            int64_t imm = ins->ops[1].u.imm;
            bool is_cmn = (imm < 0);
            uint64_t u = is_cmn ? (0u - (uint64_t)imm) : (uint64_t)imm;
            const char *m = is_cmn ? "cmn" : "cmp";
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            if (u > 0xFFFu && (u & 0xFFFu) == 0u && (u >> 12u) <= 0xFFFu) {
                fprintf(out, "\t%s %s, #%" PRIu64 ", lsl #12\n", m, r0, u >> 12u);
            } else {
                fprintf(out, "\t%s %s, #%" PRIu64 "\n", m, r0, u);
            }
            return;
        }

        case MI_A64_CCMP:
            fmt_gp_zr(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            if (ins->ops[1].kind == MOP_IMM) {
                fprintf(out, "\tccmp %s, #%" PRId64 ", #%u, %s\n",
                        r0, ins->ops[1].u.imm, (unsigned)(ins->aux_width & 15u),
                        cond_str(ins->ops[2].u.cond));
            } else {
                fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
                fprintf(out, "\tccmp %s, %s, #%u, %s\n",
                        r0, r1, (unsigned)(ins->aux_width & 15u),
                        cond_str(ins->ops[2].u.cond));
            }
            return;

        case MI_A64_CMP_SXTW:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 4u);
            fprintf(out, "\tcmp %s, %s, sxtw\n", r0, r1);
            return;

        case MI_A64_CMP_ASR63:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u);
            fprintf(out, "\tcmp %s, %s, asr #63\n", r0, r1);
            return;

        case MI_A64_CSET:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fprintf(out, "\tcset %s, %s\n", r0, cond_str(ins->ops[1].u.cond));
            return;

        case MI_A64_CSEL:
        case MI_A64_CSINC:
            fmt_gp_zr(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_gp_zr(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s, %s\n",
                    ins->op == MI_A64_CSINC ? "csinc" : "csel",
                    r0, r1, r2, cond_str(ins->ops[3].u.cond));
            return;

        case MI_A64_CNEG:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tcneg %s, %s, %s\n", r0, r1, cond_str(ins->ops[2].u.cond));
            return;

        case MI_A64_UBFX:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, #%u, #%u\n",
                    ins->aux_id == 1u ? "ubfiz" : "ubfx", r0, r1,
                    (unsigned)ins->aux_width, (unsigned)ins->aux_lane2);
            return;

        case MI_A64_LDR:
            emit_ldr_str(out, true, ins->ops[0].u.preg, ins->ops[1].u.preg,
                         ins->ops[2].u.imm, ins->width, ins->is_signed,
                         ins->aux_id2 == 8u, ins->addr_mode);
            return;

        case MI_A64_STR:
            emit_ldr_str(out, false, ins->ops[0].u.preg, ins->ops[1].u.preg,
                         ins->ops[2].u.imm, ins->width, false, false, ins->addr_mode);
            return;

        case MI_A64_LDR_REG:
        case MI_A64_STR_REG: {
            bool is_ld = (ins->op == MI_A64_LDR_REG);
            MPReg d = ins->ops[0].u.preg;
            bool is_s64 = is_ld && ins->is_signed && (ins->width == 4u || ins->aux_id2 == 8u);
            if (a64_is_fp_preg(d)) fmt_fp(r0, sizeof(r0), d, ins->width);
            else fmt_gp_zr(r0, sizeof(r0), d, is_s64 ? 8u : (ins->width <= 4u ? 4u : 8u));
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u);
            uint8_t ext_mode = ins->aux_lane2; /* 0=lsl x, 1=sxtw w, 2=uxtw w */
            bool is_w_idx = (ext_mode == 1u || ext_mode == 2u);
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, is_w_idx ? 4u : 8u);
            const char *m = is_ld
                ? (a64_is_fp_preg(d) ? "ldr"
                   : (ins->is_signed
                      ? (ins->width == 1u ? "ldrsb"
                         : ins->width == 2u ? "ldrsh"
                         : ins->width == 4u ? "ldrsw" : "ldr")
                      : (ins->width == 1u ? "ldrb" : ins->width == 2u ? "ldrh" : "ldr")))
                : (a64_is_fp_preg(d) ? "str" : (ins->width == 1u ? "strb" : ins->width == 2u ? "strh" : "str"));
            if (is_w_idx) {
                const char *ext_s = (ext_mode == 1u) ? "sxtw" : "uxtw";
                if (ins->aux_width == 0u) {
                    fprintf(out, "\t%s %s, [%s, %s, %s]\n", m, r0, r1, r2, ext_s);
                } else {
                    fprintf(out, "\t%s %s, [%s, %s, %s #%u]\n", m, r0, r1, r2, ext_s, (unsigned)ins->aux_width);
                }
            } else if (ins->aux_width == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", m, r0, r1, r2);
            } else {
                fprintf(out, "\t%s %s, [%s, %s, lsl #%u]\n", m, r0, r1, r2, (unsigned)ins->aux_width);
            }
            return;
        }

        case MI_A64_LDP:
        case MI_A64_STP: {
            const char *m = (ins->op == MI_A64_LDP) ? "ldp" : "stp";
            if (a64_is_fp_preg(ins->ops[0].u.preg)) {
                fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
                fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            } else {
                fmt_gp_zr(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
                fmt_gp_zr(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            }
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, 8u);
            int64_t off = ins->ops[3].u.imm;
            if (ins->addr_mode == MADDR_PRE_INDEX) {
                fprintf(out, "\t%s %s, %s, [%s, #%" PRId64 "]!\n", m, r0, r1, r2, off);
            } else if (ins->addr_mode == MADDR_POST_INDEX) {
                fprintf(out, "\t%s %s, %s, [%s], #%" PRId64 "\n", m, r0, r1, r2, off);
            } else if (off == 0) {
                fprintf(out, "\t%s %s, %s, [%s]\n", m, r0, r1, r2);
            } else {
                fprintf(out, "\t%s %s, %s, [%s, #%" PRId64 "]\n", m, r0, r1, r2, off);
            }
            return;
        }

        case MI_A64_SYM_ADDR: {
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            const char *name = ins->ops[1].u.sym.name;
            if (name && strncmp(name, "__pir_lsda_", 11) == 0) ctx->need_uw_tbl = true;
            bool use_got     = ins->ops[1].u.sym.use_got;
            if (pir_asm_is_macho(target)) {
                if (use_got) {
                    fprintf(out, "\tadrp %s, ", r0); a64_emit_sym(out, target, name); fputs("@GOTPAGE\n", out);
                    fprintf(out, "\tldr %s, [%s, ", r0, r0); a64_emit_sym(out, target, name); fputs("@GOTPAGEOFF]\n", out);
                } else {
                    fprintf(out, "\tadrp %s, ", r0); a64_emit_sym(out, target, name); fputs("@PAGE\n", out);
                    fprintf(out, "\tadd %s, %s, ", r0, r0); a64_emit_sym(out, target, name); fputs("@PAGEOFF\n", out);
                }
            } else {
                if (use_got && pir_asm_obj_format(target) != PIR_OBJ_COFF) {
                    fprintf(out, "\tadrp %s, :got:", r0); a64_emit_sym(out, target, name); fputc('\n', out);
                    fprintf(out, "\tldr %s, [%s, :got_lo12:", r0, r0); a64_emit_sym(out, target, name); fputs("]\n", out);
                } else {
                    fprintf(out, "\tadrp %s, ", r0); a64_emit_sym(out, target, name); fputc('\n', out);
                    fprintf(out, "\tadd %s, %s, :lo12:", r0, r0); a64_emit_sym(out, target, name); fputc('\n', out);
                }
            }
            return;
        }

        case MI_A64_TLS_ADDR: {
            const char *name = ins->ops[1].u.sym.name;
            if (pir_asm_is_macho(target)) {
                /* Darwin ARM64 TLV thunk call (returns thread-local address in x0). */
                fputs("\tadrp x0, ", out); a64_emit_sym(out, target, name); fputs("@TLVPPAGE\n", out);
                fputs("\tldr x0, [x0, ", out); a64_emit_sym(out, target, name); fputs("@TLVPPAGEOFF]\n", out);
                fprintf(out, "\tldr x8, [x0]\n");
                fprintf(out, "\tblr x8\n");
            } else if (pir_asm_obj_format(target) == PIR_OBJ_COFF) {
                /* Windows ARM64 implicit TLS via TEB [x18, #0x58] + _tls_index + SECREL12 */
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
                fputs("\tadrp x16, _tls_index\n", out);
                fputs("\tldr w16, [x16, :lo12:_tls_index]\n", out);
                fputs("\tldr x17, [x18, #88]\n", out);
                fputs("\tldr x16, [x17, x16, lsl #3]\n", out);
                fputs("\tadd x16, x16, :secrel_hi12:", out); a64_emit_sym(out, target, name); fputc('\n', out);
                fprintf(out, "\tadd %s, x16, :secrel_lo12:", r0); a64_emit_sym(out, target, name); fputc('\n', out);
            } else if (ins->ops[1].u.sym.use_got) {
                /* Linux ELF initial-exec TLS for extern/weak symbols */
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
                fputs("\tadrp x16, :gottprel:", out); a64_emit_sym(out, target, name); fputc('\n', out);
                fputs("\tldr x16, [x16, :gottprel_lo12:", out); a64_emit_sym(out, target, name); fputs("]\n", out);
                fprintf(out, "\tmrs %s, TPIDR_EL0\n", r0);
                fprintf(out, "\tadd %s, %s, x16\n", r0, r0);
            } else {
                /* Linux ELF local-exec TLS */
                fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
                fprintf(out, "\tmrs %s, TPIDR_EL0\n", r0);
                fprintf(out, "\tadd %s, %s, :tprel_hi12:", r0, r0); a64_emit_sym(out, target, name); fputc('\n', out);
                fprintf(out, "\tadd %s, %s, :tprel_lo12_nc:", r0, r0); a64_emit_sym(out, target, name); fputc('\n', out);
            }
            return;
        }

        case MI_A64_LDAR: {
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u);
            const char *m = (ins->width == 1u) ? "ldarb" : (ins->width == 2u) ? "ldarh" : "ldar";
            fprintf(out, "\t%s %s, [%s]\n", m, r0, r1);
            return;
        }

        case MI_A64_STLR: {
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u);
            const char *m = (ins->width == 1u) ? "stlrb" : (ins->width == 2u) ? "stlrh" : "stlr";
            fprintf(out, "\t%s %s, [%s]\n", m, r0, r1);
            return;
        }

        case MI_A64_DMB: {
            PirMemOrder ord = (PirMemOrder)ins->aux_id;
            const char *opt = (ord == PIR_ORDER_ACQUIRE) ? "ishld" : "ish";
            fprintf(out, "\tdmb %s\n", opt);
            return;
        }

        case MI_A64_ATOMIC_RMW: {
            uint32_t seq = ctx->local_seq++;
            uint8_t rw = ins->width <= 4u ? 4u : 8u;
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, rw); /* dst_old (early-clobber) */
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 8u); /* ptr */
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, rw); /* val */
            const char *t1 = (rw == 4u) ? "w16" : "x16";
            PirMemOrder ord = (PirMemOrder)ins->aux_id2;
            bool acq = (ord == PIR_ORDER_ACQUIRE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            bool rel = (ord == PIR_ORDER_RELEASE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            const char *sfx = (ins->width == 1u) ? "b" : (ins->width == 2u) ? "h" : "";
            const char *ldm = acq ? "ldaxr" : "ldxr";
            const char *stm = rel ? "stlxr" : "stxr";
            fprintf(out, "%sARM_%u_%u:\n", lp, mf->fn_index, seq);
            fprintf(out, "\t%s%s %s, [%s]\n", ldm, sfx, r0, r1);
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_ADD:  fprintf(out, "\tadd %s, %s, %s\n", t1, r0, r2); break;
                case PIR_RMW_SUB:  fprintf(out, "\tsub %s, %s, %s\n", t1, r0, r2); break;
                case PIR_RMW_AND:  fprintf(out, "\tand %s, %s, %s\n", t1, r0, r2); break;
                case PIR_RMW_OR:   fprintf(out, "\torr %s, %s, %s\n", t1, r0, r2); break;
                case PIR_RMW_XOR:  fprintf(out, "\teor %s, %s, %s\n", t1, r0, r2); break;
                case PIR_RMW_XCHG: fprintf(out, "\tmov %s, %s\n", t1, r2); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
                    fprintf(stderr, "pirc internal error: arm64 asm unhandled PirRmwOp %u\n",
                            (unsigned)ins->aux_id);
                    ctx->had_error = true;
                    return;
            }
            fprintf(out, "\t%s%s w17, %s, [%s]\n", stm, sfx, t1, r1);
            fprintf(out, "\tcbnz w17, %sARM_%u_%u\n", lp, mf->fn_index, seq);
            return;
        }

        case MI_A64_ATOMIC_CAS: {
            uint32_t seq = ctx->local_seq++;
            uint8_t rw = ins->width <= 4u ? 4u : 8u;
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, rw); /* dst_old */
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, 4u); /* dst_ok */
            fmt_gp(r2, sizeof(r2), ins->ops[2].u.preg, 8u); /* ptr */
            fmt_gp(r3, sizeof(r3), ins->ops[3].u.preg, rw); /* expected */
            char r4[16];
            fmt_gp(r4, sizeof(r4), ins->ops[4].u.preg, rw); /* desired */
            PirMemOrder ord = (PirMemOrder)ins->aux_id;
            bool acq = (ord == PIR_ORDER_ACQUIRE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            bool rel = (ord == PIR_ORDER_RELEASE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            const char *sfx = (ins->width == 1u) ? "b" : (ins->width == 2u) ? "h" : "";
            const char *ldm = acq ? "ldaxr" : "ldxr";
            const char *stm = rel ? "stlxr" : "stxr";
            fprintf(out, "%sCAS_%u_%u:\n", lp, mf->fn_index, seq);
            fprintf(out, "\t%s%s %s, [%s]\n", ldm, sfx, r0, r2);
            fprintf(out, "\tcmp %s, %s\n", r0, r3);
            fprintf(out, "\tb.ne %sCASF_%u_%u\n", lp, mf->fn_index, seq);
            fprintf(out, "\t%s%s w16, %s, [%s]\n", stm, sfx, r4, r2);
            fprintf(out, "\tcbnz w16, %sCAS_%u_%u\n", lp, mf->fn_index, seq);
            fprintf(out, "\tmov %s, #1\n", r1);
            fprintf(out, "\tb %sCASD_%u_%u\n", lp, mf->fn_index, seq);
            fprintf(out, "%sCASF_%u_%u:\n", lp, mf->fn_index, seq);
            fprintf(out, "\tclrex\n");
            fprintf(out, "\tmov %s, #0\n", r1);
            fprintf(out, "%sCASD_%u_%u:\n", lp, mf->fn_index, seq);
            return;
        }

        case MI_A64_FMOV_RR:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tmov %s.16b, %s.16b\n", r0, r1);
            return;

        case MI_A64_FMOV_IMM: {
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            int64_t enc = ins->ops[1].u.imm;
            if (enc < 0) {
                fprintf(out, "\tfmov %s, %s\n", r0, ins->width <= 4u ? "wzr" : "xzr");
            } else {
                uint32_t imm8 = (uint32_t)enc & 0xFFu;
                uint64_t a    = (imm8 >> 7u) & 1u;
                uint64_t b    = (imm8 >> 6u) & 1u;
                uint64_t cd   = (imm8 >> 4u) & 3u;
                uint64_t efgh = imm8 & 0xFu;
                uint64_t exp  = (b ? 1020u : 1024u) + cd;
                uint64_t bits = (a << 63u) | (exp << 52u) | (efgh << 48u);
                double val = 0.0;
                memcpy(&val, &bits, sizeof(val));
                fprintf(out, "\tfmov %s, #%.8f\n", r0, val);
            }
            return;
        }

        case MI_A64_FMOV_G2F:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tfmov %s, %s\n", r0, r1);
            return;

        case MI_A64_FMOV_F2G:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tfmov %s, %s\n", r0, r1);
            return;

        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL: case MI_A64_FDIV:
        case MI_A64_FMINNM: case MI_A64_FMAXNM:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_fp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s\n", a64_op_mnem(ins->op), r0, r1, r2);
            return;

        case MI_A64_FMADD: {
            static const char *const FMADD_M[4] = { "fmadd", "fmsub", "fnmsub", "fnmadd" };
            const char *m = (ins->aux_id < 4u) ? FMADD_M[ins->aux_id] : "fmadd";
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_fp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fmt_fp(r3, sizeof(r3), ins->ops[3].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s, %s\n", m, r0, r1, r2, r3);
            return;
        }

        case MI_A64_FNEG:   case MI_A64_FABS:   case MI_A64_FSQRT:
        case MI_A64_FRINTM: case MI_A64_FRINTP: case MI_A64_FRINTZ: case MI_A64_FRINTA:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s\n", a64_op_mnem(ins->op), r0, r1);
            return;

        case MI_A64_FCMP:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tfcmp %s, %s\n", r0, r1);
            return;

        case MI_A64_FCSEL:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width);
            fmt_fp(r2, sizeof(r2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\tfcsel %s, %s, %s, %s\n", r0, r1, r2, cond_str(ins->ops[3].u.cond));
            return;

        case MI_A64_FCVT:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->width == 8u ? 4u : 8u);
            fprintf(out, "\tfcvt %s, %s\n", r0, r1);
            return;

        case MI_A64_SCVTF: case MI_A64_UCVTF:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->aux_width);
            fprintf(out, "\t%s %s, %s\n", ins->op == MI_A64_SCVTF ? "scvtf" : "ucvtf", r0, r1);
            return;

        case MI_A64_FCVTZS: case MI_A64_FCVTZU: {
            bool is_s = (ins->op == MI_A64_FCVTZS);
            const char *m = (ins->aux_id == 1u) ? (is_s ? "fcvtms" : "fcvtmu")
                          : (ins->aux_id == 2u) ? (is_s ? "fcvtps" : "fcvtpu")
                                                : (is_s ? "fcvtzs" : "fcvtzu");
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_fp(r1, sizeof(r1), ins->ops[1].u.preg, ins->aux_width);
            fprintf(out, "\t%s %s, %s\n", m, r0, r1);
            return;
        }

        /* NEON SIMD */
        case MI_A64_VAND:
            if (ins->aux_id == 1u) {
                fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
                if (ins->aux_width != 0u) {
                    fprintf(out, "\tbic %s.%s, #0x%x, lsl #%u\n",
                            r0, arr_str(ins->arr), (unsigned)(ins->ops[1].u.imm & 0xFF),
                            (unsigned)ins->aux_width);
                } else {
                    fprintf(out, "\tbic %s.%s, #0x%x\n",
                            r0, arr_str(ins->arr), (unsigned)(ins->ops[1].u.imm & 0xFF));
                }
                return;
            }
            /* fall through */
        case MI_A64_VADD:  case MI_A64_VSUB:  case MI_A64_VMUL:  case MI_A64_VMLA:  case MI_A64_VUQSUB:
        case MI_A64_VSMIN: case MI_A64_VSMAX: case MI_A64_VUMIN: case MI_A64_VUMAX:
        case MI_A64_VORR:  case MI_A64_VEOR:  case MI_A64_VBIT:
        case MI_A64_VFADD: case MI_A64_VFSUB: case MI_A64_VFMUL: case MI_A64_VFMLA: case MI_A64_VFDIV:
        case MI_A64_VCMEQ: case MI_A64_VCMGT: case MI_A64_VCMGE: case MI_A64_VCMHI: case MI_A64_VCMHS:
        case MI_A64_VFCMEQ: case MI_A64_VFCMGT: case MI_A64_VFCMGE:
        case MI_A64_VSHL_S: case MI_A64_VSHL_U: {
            const char *m = (ins->op == MI_A64_VFMLA) ? (ins->aux_id ? "fmls" : "fmla")
                          : (ins->op == MI_A64_VMLA)  ? (ins->aux_id ? "mls"  : "mla")
                                                      : a64_op_mnem(ins->op);
            const char *a = arr_str(ins->arr);
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fmt_v(r2, sizeof(r2), ins->ops[2].u.preg);
            fprintf(out, "\t%s %s.%s, %s.%s, %s.%s\n", m, r0, a, r1, a, r2, a);
            return;
        }

        case MI_A64_VSHL_IMM:
        case MI_A64_VSHR_U_IMM:
        case MI_A64_VSHR_S_IMM: {
            const char *a = arr_str(ins->arr);
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s.%s, %s.%s, #%" PRId64 "\n",
                    a64_op_mnem(ins->op), r0, a, r1, a, ins->ops[2].u.imm);
            return;
        }

        case MI_A64_VSMULL: case MI_A64_VUMULL:
        case MI_A64_VSMLAL: case MI_A64_VUMLAL: {
            const char *m = (ins->op == MI_A64_VSMULL) ? "smull"
                          : (ins->op == MI_A64_VUMULL) ? "umull"
                          : (ins->op == MI_A64_VSMLAL) ? (ins->aux_id ? "smlsl" : "smlal")
                                                       : (ins->aux_id ? "umlsl" : "umlal");
            const char *da = (ins->arr == MARR_8H) ? "8h"
                           : (ins->arr == MARR_4S) ? "4s" : "2d";
            const char *sa = (ins->arr == MARR_8H) ? "8b"
                           : (ins->arr == MARR_4S) ? "4h" : "2s";
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fmt_v(r2, sizeof(r2), ins->ops[2].u.preg);
            fprintf(out, "\t%s %s.%s, %s.%s, %s.%s\n", m, r0, da, r1, sa, r2, sa);
            return;
        }

        case MI_A64_VMVN: case MI_A64_VFNEG: case MI_A64_VFABS: case MI_A64_VNEG: case MI_A64_VABS:
        case MI_A64_VSCVTF: case MI_A64_VUCVTF: case MI_A64_VFCVTZS: case MI_A64_VFCVTZU:
        case MI_A64_VREV64: {
            const char *a = arr_str(ins->arr);
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s.%s, %s.%s\n", a64_op_mnem(ins->op), r0, a, r1, a);
            return;
        }

        case MI_A64_VEXT: {
            const char *ba = (ins->width == 8u) ? "8b" : "16b";
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fmt_v(r2, sizeof(r2), ins->ops[2].u.preg);
            fprintf(out, "\text %s.%s, %s.%s, %s.%s, #%u\n",
                    r0, ba, r1, ba, r2, ba, (unsigned)ins->aux_width);
            return;
        }

        case MI_A64_VUABDL:
        case MI_A64_VUABAL:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fmt_v(r2, sizeof(r2), ins->ops[2].u.preg);
            fprintf(out, "\t%s %s.8h, %s.8b, %s.8b\n",
                    ins->op == MI_A64_VUABAL ? "uabal" : "uabdl", r0, r1, r2);
            return;

        case MI_A64_VDUP_GP:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->arr == MARR_2D ? 8u : 4u);
            fprintf(out, "\tdup %s.%s, %s\n", r0, arr_str(ins->arr), r1);
            return;

        case MI_A64_VDUP_LANE:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tdup %s.%s, %s.%s[0]\n", r0, arr_str(ins->arr), r1, arr_elem_str(ins->arr));
            return;

        case MI_A64_VUMOV:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->arr == MARR_2D ? 8u : 4u);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tumov %s, %s.%s[%u]\n", r0, r1, arr_elem_str(ins->arr), (unsigned)ins->aux_width);
            return;

        case MI_A64_VFMOV_LANE:
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tmov %s, %s.%s[%u]\n", r0, r1, arr_elem_str(ins->arr), (unsigned)ins->aux_width);
            return;

        case MI_A64_VINS_GP:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_gp(r1, sizeof(r1), ins->ops[1].u.preg, ins->arr == MARR_2D ? 8u : 4u);
            fprintf(out, "\tins %s.%s[%u], %s\n", r0, arr_elem_str(ins->arr), (unsigned)ins->aux_width, r1);
            return;

        case MI_A64_VINS_LANE:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tins %s.%s[%u], %s.%s[%u]\n", r0, arr_elem_str(ins->arr), (unsigned)ins->aux_width,
                    r1, arr_elem_str(ins->arr), (unsigned)ins->aux_lane2);
            return;

        case MI_A64_VCNT:
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\tcnt %s.8b, %s.8b\n", r0, r1);
            return;

        case MI_A64_VADDV: {
            MVecArr a = (ins->arr == MARR_NONE) ? MARR_8B : ins->arr;
            uint8_t ew = (a == MARR_4H || a == MARR_8H) ? 2u
                       : (a == MARR_4S)                 ? 4u : 1u;
            fmt_fp(r0, sizeof(r0), ins->ops[0].u.preg, ew);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fprintf(out, "\taddv %s, %s.%s\n", r0, r1, arr_str(a));
            return;
        }

        case MI_VEC_CVT: {
            static const struct { const char *m, *da, *sa; } CVTS[] = {
                [PIR_VCVT_SEXT_B2H]    = { "sxtl",  "8h", "8b" },
                [PIR_VCVT_SEXT_H2W]    = { "sxtl",  "4s", "4h" },
                [PIR_VCVT_SEXT_W2D]    = { "sxtl",  "2d", "2s" },
                [PIR_VCVT_ZEXT_B2H]    = { "uxtl",  "8h", "8b" },
                [PIR_VCVT_ZEXT_H2W]    = { "uxtl",  "4s", "4h" },
                [PIR_VCVT_ZEXT_W2D]    = { "uxtl",  "2d", "2s" },
                [PIR_VCVT_TRUNC_H2B]   = { "xtn",   "8b", "8h" },
                [PIR_VCVT_TRUNC_W2H]   = { "xtn",   "4h", "4s" },
                [PIR_VCVT_TRUNC_D2W]   = { "xtn",   "2s", "2d" },
                [PIR_VCVT_FPEXT_S2D]   = { "fcvtl", "2d", "2s" },
                [PIR_VCVT_FPTRUNC_D2S] = { "fcvtn", "2s", "2d" },
            };
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            if (ins->aux_id < sizeof(CVTS) / sizeof(CVTS[0]) && CVTS[ins->aux_id].m) {
                fprintf(out, "\t%s %s.%s, %s.%s\n",
                        CVTS[ins->aux_id].m, r0, CVTS[ins->aux_id].da, r1, CVTS[ins->aux_id].sa);
                return;
            }
            fprintf(stderr, "pirc internal error: arm64 asm unhandled MI_VEC_CVT kind %u\n",
                    (unsigned)ins->aux_id);
            ctx->had_error = true;
            return;
        }

        case MI_VEC_SHUFFLE: {
            fmt_v(r0, sizeof(r0), ins->ops[0].u.preg);
            fmt_v(r1, sizeof(r1), ins->ops[1].u.preg);
            fmt_v(r2, sizeof(r2), ins->ops[2].u.preg);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u) {
                static const char *const PM[4] = { "uzp1", "uzp2", "zip1", "zip2" };
                const char *a = arr_str(ins->arr);
                fprintf(out, "\t%s %s.%s, %s.%s, %s.%s\n",
                        PM[ins->aux_id - 1u], r0, a, r1, a, r2, a);
                return;
            }
            const char *ba = (ins->width == 8u) ? "8b" : "16b";
            fprintf(out, "\text %s.%s, %s.%s, %s.%s, #%u\n",
                    r0, ba, r1, ba, r2, ba, (unsigned)ins->aux_width);
            return;
        }

        /* Control Flow */
        case MI_A64_B:
            fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_A64_BCOND: {
            uint32_t dst_b = redir_blk(ctx, ins->ops[1].u.block_id);
            if (ctx->need_branch_relax) {
                fprintf(out, "\tb.%s .+8\n\tb %sBB%u_%u\n",
                        cond_str(pir_asm_invert_cond(ins->ops[0].u.cond)), lp, mf->fn_index, dst_b);
            } else {
                fprintf(out, "\tb.%s %sBB%u_%u\n", cond_str(ins->ops[0].u.cond),
                        lp, mf->fn_index, dst_b);
            }
            return;
        }

        case MI_A64_CBZ:
        case MI_A64_CBNZ: {
            uint32_t dst_b = redir_blk(ctx, ins->ops[1].u.block_id);
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, ins->width);
            if (ctx->need_branch_relax) {
                fprintf(out, "\t%s %s, .+8\n\tb %sBB%u_%u\n",
                        ins->op == MI_A64_CBZ ? "cbnz" : "cbz",
                        r0, lp, mf->fn_index, dst_b);
            } else {
                fprintf(out, "\t%s %s, %sBB%u_%u\n", ins->op == MI_A64_CBZ ? "cbz" : "cbnz",
                        r0, lp, mf->fn_index, dst_b);
            }
            return;
        }

        case MI_A64_TBZ:
        case MI_A64_TBNZ: {
            uint32_t bit = (uint32_t)ins->ops[1].u.imm & 63u;
            uint32_t dst_b = redir_blk(ctx, ins->ops[2].u.block_id);
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, bit >= 32u ? 8u : 4u);
            if (a64_asm_should_relax_tbz(ctx, dst_b)) {
                fprintf(out, "\t%s %s, #%u, .+8\n\tb %sBB%u_%u\n",
                        ins->op == MI_A64_TBZ ? "tbnz" : "tbz",
                        r0, bit, lp, mf->fn_index, dst_b);
            } else {
                fprintf(out, "\t%s %s, #%u, %sBB%u_%u\n",
                        ins->op == MI_A64_TBZ ? "tbz" : "tbnz",
                        r0, bit, lp, mf->fn_index, dst_b);
            }
            return;
        }

        case MI_A64_BL:
            if (ins->aux_id > 0u) {
                uint32_t sid = ctx->uw_lpads.len;
                PIR_VEC_PUSH(&ctx->uw_lpads, ins->aux_id);
                fprintf(out, "%sUWB_%u_%u:\n", lp, mf->fn_index, sid);
                fputs("\tbl ", out);
                a64_emit_sym(out, target, ins->ops[0].u.sym.name);
                fputc('\n', out);
                fprintf(out, "%sUWE_%u_%u:\n", lp, mf->fn_index, sid);
                return;
            }
            fputs("\tbl ", out);
            a64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputc('\n', out);
            return;

        case MI_A64_BLR:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            if (ins->aux_id > 0u) {
                uint32_t sid = ctx->uw_lpads.len;
                PIR_VEC_PUSH(&ctx->uw_lpads, ins->aux_id);
                fprintf(out, "%sUWB_%u_%u:\n\tblr %s\n%sUWE_%u_%u:\n",
                        lp, mf->fn_index, sid, r0, lp, mf->fn_index, sid);
                return;
            }
            fprintf(out, "\tblr %s\n", r0);
            return;

        case MI_A64_TAIL_B:
            fputs("\tb ", out);
            a64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputc('\n', out);
            return;

        case MI_A64_TAIL_BR:
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, 8u);
            fprintf(out, "\tbr %s\n", r0);
            return;

        case MI_A64_SWITCH_TBL: {
            bool is32 = (ins->width == 4u);
            fmt_gp(r0, sizeof(r0), ins->ops[0].u.preg, is32 ? 4u : 8u);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            const char *idx_reg = is32 ? "w16" : "x16";
            const char *tmp_reg = is32 ? "w17" : "x17";
            /* Compute idx = val - min_val (use r0 directly when min_val == 0!) */
            if (jt->min_val == 0) {
                idx_reg = r0;
            } else if (jt->min_val > 0 && jt->min_val <= 4095) {
                fprintf(out, "\tsub %s, %s, #%" PRId64 "\n", idx_reg, r0, jt->min_val);
            } else if (!is32 && jt->min_val < 0 && jt->min_val >= -4095) {
                fprintf(out, "\tadd x16, %s, #%" PRId64 "\n", r0, -jt->min_val);
            } else {
                uint64_t mv = (uint64_t)jt->min_val;
                fprintf(out, "\tmovz %s, #%u\n", tmp_reg, (unsigned)(mv & 0xFFFFu));
                if ((mv >> 16u) & 0xFFFFu) fprintf(out, "\tmovk %s, #%u, lsl #16\n", tmp_reg, (unsigned)((mv >> 16u) & 0xFFFFu));
                if (!is32 && ((mv >> 32u) & 0xFFFFu)) fprintf(out, "\tmovk x17, #%u, lsl #32\n", (unsigned)((mv >> 32u) & 0xFFFFu));
                if (!is32 && ((mv >> 48u) & 0xFFFFu)) fprintf(out, "\tmovk x17, #%u, lsl #48\n", (unsigned)((mv >> 48u) & 0xFFFFu));
                fprintf(out, "\tsub %s, %s, %s\n", idx_reg, r0, tmp_reg);
            }
            if (!jt->skip_bounds_check) {
                uint32_t max_idx = jt->num_entries - 1u;
                if (max_idx <= 4095u) {
                    fprintf(out, "\tcmp %s, #%u\n", idx_reg, max_idx);
                } else {
                    fprintf(out, "\tmovz %s, #%u\n", tmp_reg, max_idx & 0xFFFFu);
                    if (max_idx >> 16u) fprintf(out, "\tmovk %s, #%u, lsl #16\n", tmp_reg, max_idx >> 16u);
                    fprintf(out, "\tcmp %s, %s\n", idx_reg, tmp_reg);
                }
                if (ctx->need_branch_relax) {
                    fprintf(out, "\tb.ls .+8\n\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, jt->default_blk));
                } else {
                    fprintf(out, "\tb.hi %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, jt->default_blk));
                }
            }
            if (!ctx->need_branch_relax) {
                /* Jump tables are emitted right after the function in the same text section;
                 * within +-1 MiB, a single PC-relative ADR x17 avoids ADRP+ADD and relocations. */
                fprintf(out, "\tadr x17, %sJT%u_%u\n", lp, mf->fn_index, jtid);
            } else if (pir_asm_is_macho(target)) {
                fprintf(out, "\tadrp x17, %sJT%u_%u@PAGE\n", lp, mf->fn_index, jtid);
                fprintf(out, "\tadd x17, x17, %sJT%u_%u@PAGEOFF\n", lp, mf->fn_index, jtid);
            } else {
                fprintf(out, "\tadrp x17, %sJT%u_%u\n", lp, mf->fn_index, jtid);
                fprintf(out, "\tadd x17, x17, :lo12:%sJT%u_%u\n", lp, mf->fn_index, jtid);
            }
            if (ctx->use_jt16) {
                fprintf(out, "\tldrsh x16, [x17, %s, %s #1]\n", idx_reg, is32 ? "uxtw" : "lsl");
                fprintf(out, "\tadd x16, x17, x16, lsl #2\n");
            } else {
                fprintf(out, "\tldrsw x16, [x17, %s, %s #2]\n", idx_reg, is32 ? "uxtw" : "lsl");
                fprintf(out, "\tadd x16, x17, x16\n");
            }
            fprintf(out, "\tbr x16\n");
            return;
        }

        case MI_A64_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_A64_UDF:
            fprintf(out, "\tudf #0\n");
            return;

        default:
            pir_asm_unexpected_op("arm64", ins->op);
    }
}

static void a64_emit_jtables16(FILE *out, const PirTargetSpec *target, const MFunc *mf,
                               const uint32_t *blk_redir) {
    const char *lp = pir_asm_lbl_pfx(target);
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        /* 4-byte align each table so (LBB - LJT) is an exact multiple of 4. */
        fputs("\t.p2align 2\n", out);
        fprintf(out, "%sJT%u_%u:\n", lp, mf->fn_index, j);
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            uint32_t raw_dst = jt->targets[k];
            uint32_t dst = (blk_redir && raw_dst < mf->blocks.len) ? blk_redir[raw_dst] : raw_dst;
            /* Use signed '/ 4' rather than '>> 2' (GNU as treats '>>' as logical shift). */
            fprintf(out, "\t.short (%sBB%u_%u - %sJT%u_%u) / 4\n",
                    lp, mf->fn_index, dst, lp, mf->fn_index, j);
        }
    }
}

static bool a64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    A64AsmCtx *ctx = (A64AsmCtx *)em->ctx;
    ctx->had_error = false;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const PirFunction *fn = mf->pir_fn;
    const char *lp = pir_asm_lbl_pfx(target);

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "%", a64_needs_sym_quote);

    uint32_t nblks = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_A64_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    /* Identify tight inner loop-header blocks (<= 64 insts, no calls) for 16B alignment. */
    bool     *is_loop_hdr  = (bool *)calloc((size_t)nblks + 1u, sizeof(bool));
    uint32_t *blk_inst_pfx = (uint32_t *)calloc((size_t)nblks + 1u, sizeof(uint32_t));
    uint32_t *blk_call_pfx = (uint32_t *)calloc((size_t)nblks + 1u, sizeof(uint32_t));
    if (!is_loop_hdr || !blk_inst_pfx || !blk_call_pfx) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        uint32_t ic = 0u, cc = 0u;
        if (!blk_skip[b]) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                ic++;
                if (ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                    ins->op == MI_A64_TLS_ADDR) {
                    cc++;
                }
            }
        }
        blk_inst_pfx[b + 1u] = blk_inst_pfx[b] + ic;
        blk_call_pfx[b + 1u] = blk_call_pfx[b] + cc;
    }
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
                ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) {
                uint32_t tgt_idx = (ins->op == MI_A64_B) ? 0u
                                 : (ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) ? 2u : 1u;
                uint32_t dst = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
                if (dst > 0u && dst <= b && dst < nblks) {
                    uint32_t loop_insts = blk_inst_pfx[b + 1u] - blk_inst_pfx[dst];
                    uint32_t loop_calls = blk_call_pfx[b + 1u] - blk_call_pfx[dst];
                    if (loop_insts <= 64u && loop_calls == 0u) {
                        is_loop_hdr[dst] = true;
                    }
                }
            }
        }
    }
    free(blk_inst_pfx);
    free(blk_call_pfx);

    /* Compute per-block worst-case instruction offsets for per-branch TBZ/TBNZ relaxation
     * and function-wide 19-bit branch / 16-bit jump-table range checks. */
    uint64_t *blk_est_start = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    uint64_t *blk_est_end   = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    if (nblks && (!blk_est_start || !blk_est_end)) abort();
    uint64_t est_insts = 0u;
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (!blk_skip[b] && b > 0u && is_loop_hdr[b]) est_insts += 3u;
        blk_est_start[b] = est_insts;
        if (!blk_skip[b]) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MOpcode op = blk->insts.data[j].op;
                if (op == MI_NOP)                  est_insts += 0u;
                else if (op == MI_A64_SWITCH_TBL)  est_insts += 16u;
                else if (op == MI_A64_ATOMIC_CAS)  est_insts += 10u;
                else if (op == MI_A64_ATOMIC_RMW)  est_insts += 6u;
                else if (op == MI_A64_TLS_ADDR)    est_insts += 6u;
                else if (op == MI_A64_SYM_ADDR)    est_insts += 2u;
                else if (op == MI_A64_TBZ || op == MI_A64_TBNZ)
                                                   est_insts += 2u;
                else if (op == MI_A64_MOV_SP &&
                         (blk->insts.data[j].aux_id == 2u || blk->insts.data[j].aux_id == 3u))
                                                   est_insts += 14u;
                else                               est_insts += 1u;
            }
        }
        blk_est_end[b] = est_insts;
    }
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        est_insts += (uint64_t)mf->jtables.data[j].num_entries + 1u;
    }
    ctx->blk_est_start     = blk_est_start;
    ctx->blk_est_end       = blk_est_end;
    ctx->nblks             = nblks;
    ctx->need_branch_relax = (est_insts * 4u > 524288u);
    ctx->need_tbz_relax    = ctx->need_branch_relax;
    ctx->use_jt16          = (est_insts * 4u < 96000u) && !ctx->need_branch_relax;

    uint32_t *next_live_tbl = NULL;
    pir_asm_build_next_live(mf, blk_redir, &next_live_tbl);

    PirDwarfLocState loc_st = { 0u, false };
    bool cfi_fp_emitted = false;
    bool emit_cfi = (!mf->omit_fp && pir_asm_obj_format(target) != PIR_OBJ_COFF);
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        ctx->cur_blk = b;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) {
            if (is_loop_hdr[b]) fputs("\t.p2align 4\n", out);
            fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_live = next_live_tbl ? next_live_tbl[b] : nblks;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            /* If last two insts are `b.cond/cbz/cbnz/tbz/tbnz T; b F`:
             * - If T == next_live, invert to single `!cond F`.
             * - Else if F == b (hot self-loop back-edge!), invert to `!cond b; b T`. */
            if (j + 2u == blk->insts.len &&
                (ins->op == MI_A64_BCOND || ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                 ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) &&
                blk->insts.data[j + 1u].op == MI_A64_B) {
                uint32_t tgt_idx = (ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) ? 2u : 1u;
                uint32_t tdst = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
                uint32_t fdst = redir_blk(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (tdst == next_live || (fdst == b && tdst != b)) {
                    uint32_t inv_target = (tdst == next_live) ? fdst : b;
                    if (!(tdst == next_live && fdst == next_live)) {
                        MInst inv = *ins;
                        if (inv.op == MI_A64_BCOND)     inv.ops[0].u.cond = pir_asm_invert_cond(inv.ops[0].u.cond);
                        else if (inv.op == MI_A64_CBZ)  inv.op = MI_A64_CBNZ;
                        else if (inv.op == MI_A64_CBNZ) inv.op = MI_A64_CBZ;
                        else if (inv.op == MI_A64_TBZ)  inv.op = MI_A64_TBNZ;
                        else if (inv.op == MI_A64_TBNZ) inv.op = MI_A64_TBZ;
                        inv.ops[tgt_idx].u.block_id = inv_target;
                        emit_inst(ctx, mf, &inv);
                    }
                    if (tdst != next_live) {
                        fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, tdst);
                    }
                    break;
                }
            }
            /* Avoid redundant jump to immediately following emitted block */
            if (ins->op == MI_A64_B && redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
            if (emit_cfi && !cfi_fp_emitted &&
                ins->op == MI_A64_MOV_SP && ins->aux_id == 0u &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                ins->ops[0].u.preg == A64_FP_REG) {
                fputs("\t.cfi_def_cfa x29, 16\n", out);
                fputs("\t.cfi_offset x30, -8\n", out);
                fputs("\t.cfi_offset x29, -16\n", out);
                cfi_fp_emitted = true;
            }
        }
    }

    /* Emit PC-relative switch jump tables right after function in __TEXT (zero absolute relocs!). */
    if (ctx->use_jt16) {
        a64_emit_jtables16(out, target, mf, blk_redir);
    } else {
        pir_asm_emit_jtables(out, target, mf, blk_redir);
    }

    if (ctx->need_uw_tbl || ctx->uw_lpads.len > 0u) {
        pir_asm_emit_unwind_table(out, target, mf->fn_index, ctx->uw_lpads.data, ctx->uw_lpads.len);
        PIR_VEC_FREE(&ctx->uw_lpads);
        ctx->need_uw_tbl = false;
    }

    ctx->blk_redir     = NULL;
    ctx->blk_est_start = NULL;
    ctx->blk_est_end   = NULL;
    ctx->nblks         = 0u;
    free(blk_est_start);
    free(blk_est_end);
    free(is_loop_hdr);
    free(next_live_tbl);
    free(blk_redir);
    free(blk_skip);

    pir_asm_emit_func_epilogue(out, mod, target, mf, a64_needs_sym_quote);
    return !ctx->had_error;
}

void pir_arm64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    A64AsmCtx *ctx = (A64AsmCtx *)calloc(1u, sizeof(A64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, a64_needs_sym_quote, a64_emit_function);
    ctx->base.header_emit_text_sec = true;
}

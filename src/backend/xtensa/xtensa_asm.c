/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa (32-bit Little-Endian, Call0 ABI, soft-float) ELF Assembly Emitter.
 *
 * Emits canonical GNU/ESP-IDF Xtensa Call0 assembly with per-function backward
 * .literal pools placed directly before each function entry label (within the
 * 256 KiB backward reach of l32r), compatible with xtensa-*-elf-as (--text-section-literals)
 * and tests/xtensa_exec/xtensa_as_ld.c.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} XtStrBuf;

static void sb_append(XtStrBuf *sb, const char *s, size_t n) {
    if (sb->len + n + 1u > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2u : 1024u;
        while (ncap < sb->len + n + 1u) ncap *= 2u;
        char *nd = (char *)realloc(sb->data, ncap);
        if (!nd) abort();
        sb->data = nd;
        sb->cap  = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_puts(XtStrBuf *sb, const char *s) {
    sb_append(sb, s, strlen(s));
}

static void sb_printf(XtStrBuf *sb, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (r < 0) return;
    if ((size_t)r < sizeof(tmp)) {
        sb_append(sb, tmp, (size_t)r);
    } else {
        char *dyn = (char *)malloc((size_t)r + 1u);
        if (!dyn) abort();
        va_start(ap, fmt);
        vsnprintf(dyn, (size_t)r + 1u, fmt, ap);
        va_end(ap);
        sb_append(sb, dyn, (size_t)r);
        free(dyn);
    }
}

typedef struct {
    char *expr;
} XtLitEntry;

typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
    const uint32_t      *blk_redir;
    uint32_t             local_lbl_seq;
    uint32_t             cur_fn_idx;

    XtStrBuf             body;
    XtLitEntry          *lits;
    uint32_t             lit_len;
    uint32_t             lit_cap;
} XtAsmCtx;

static bool xt_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'a' || name[0] == 'A') && name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 15) return true;
    }
    static const char *const RESERVED[] = { "sp", "SP", "sar", "SAR", "ps", "PS" };
    for (size_t i = 0u; i < sizeof(RESERVED) / sizeof(RESERVED[0]); ++i) {
        if (strcmp(name, RESERVED[i]) == 0) return true;
    }
    return false;
}

static const char *gp_name(MPReg r) {
    static const char *const N[16] = {
        "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "a8", "a9", "a10", "a11", "a12", "a13", "a14", "a15"
    };
    return N[(uint32_t)r & 15u];
}

static uint32_t redir_blk(const XtAsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint32_t add_literal(XtAsmCtx *ctx, const char *expr) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (strcmp(ctx->lits[i].expr, expr) == 0) return i;
    }
    if (ctx->lit_len == ctx->lit_cap) {
        uint32_t ncap = ctx->lit_cap ? ctx->lit_cap * 2u : 16u;
        XtLitEntry *nl = (XtLitEntry *)realloc(ctx->lits, ncap * sizeof(XtLitEntry));
        if (!nl) abort();
        ctx->lits    = nl;
        ctx->lit_cap = ncap;
    }
    size_t n = strlen(expr);
    char *cp = (char *)malloc(n + 1u);
    if (!cp) abort();
    memcpy(cp, expr, n + 1u);
    uint32_t id = ctx->lit_len++;
    ctx->lits[id].expr = cp;
    return id;
}

static void free_literals(XtAsmCtx *ctx) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) free(ctx->lits[i].expr);
    ctx->lit_len = 0u;
}

static void emit_l32r(XtAsmCtx *ctx, MPReg dst, const char *expr) {
    uint32_t id = add_literal(ctx, expr);
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    sb_printf(&ctx->body, "\tl32r %s, %sF%u_L%u\n", gp_name(dst), lp, ctx->cur_fn_idx, id);
}

static void emit_li32(XtAsmCtx *ctx, MPReg dst, uint32_t val) {
    int32_t s32 = (int32_t)val;
    if (s32 >= -2048 && s32 <= 2047) {
        sb_printf(&ctx->body, "\tmovi %s, %" PRId32 "\n", gp_name(dst), s32);
        return;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%08" PRIx32, val);
    emit_l32r(ctx, dst, buf);
}

static void emit_add_imm32(XtAsmCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
        return;
    }
    if (s32 >= -128 && s32 <= 127) {
        sb_printf(&ctx->body, "\taddi %s, %s, %" PRId32 "\n", gp_name(dst), gp_name(src), s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32512 && (s32 & 255) == 0) {
        sb_printf(&ctx->body, "\taddmi %s, %s, %" PRId32 "\n", gp_name(dst), gp_name(src), s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32639) {
        int32_t hi = (s32 + 128) & ~255;
        int32_t lo = s32 - hi;
        if (hi >= -32768 && hi <= 32512 && lo >= -128 && lo <= 127) {
            sb_printf(&ctx->body, "\taddmi a8, %s, %" PRId32 "\n", gp_name(src), hi);
            sb_printf(&ctx->body, "\taddi %s, a8, %" PRId32 "\n", gp_name(dst), lo);
            return;
        }
    }
    emit_li32(ctx, XT_ASM_TMP, (uint32_t)s32);
    sb_printf(&ctx->body, "\tadd %s, %s, a8\n", gp_name(dst), gp_name(src));
}

static void emit_sym_lit(XtAsmCtx *ctx, MPReg dst, const char *sname, int64_t off) {
    char buf[512];
    if (xt_needs_sym_quote(sname)) {
        if (off > 0)      snprintf(buf, sizeof(buf), "\"%s\"+%" PRId64, sname, off);
        else if (off < 0) snprintf(buf, sizeof(buf), "\"%s\"%" PRId64, sname, off);
        else              snprintf(buf, sizeof(buf), "\"%s\"", sname);
    } else {
        if (off > 0)      snprintf(buf, sizeof(buf), "%s+%" PRId64, sname, off);
        else if (off < 0) snprintf(buf, sizeof(buf), "%s%" PRId64, sname, off);
        else              snprintf(buf, sizeof(buf), "%s", sname);
    }
    emit_l32r(ctx, dst, buf);
}

static bool xt_emit_header(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    (void)target;
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    fprintf(ctx->out, "# Generated by pirc (Xtensa 32-bit LE Call0 ABI soft-float)\n");
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static void emit_inst(XtAsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_RV32_SYM_ADDR:
        case MI_RV32_TLS_ADDR:
            emit_sym_lit(ctx, ins->ops[0].u.preg, ins->ops[1].u.sym.name, ins->ops[1].u.sym.offset);
            return;

        case MI_RV32_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? "l8ui"
                           : (ins->width == 2u) ? (ins->is_signed ? "l16si" : "l16ui")
                                                : "l32i";
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (fits) {
                sb_printf(&ctx->body, "\t%s %s, %s, %" PRId64 "\n", mn, gp_name(dst), gp_name(base), disp);
            } else {
                emit_add_imm32(ctx, XT_ASM_TMP, base, disp);
                sb_printf(&ctx->body, "\t%s %s, a8, 0\n", mn, gp_name(dst));
            }
            if (ins->width == 1u && ins->is_signed) {
                sb_printf(&ctx->body, "\tslli %s, %s, 24\n\tsrai %s, %s, 24\n",
                          gp_name(dst), gp_name(dst), gp_name(dst), gp_name(dst));
            }
            return;
        }

        case MI_RV32_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? "s8i"
                           : (ins->width == 2u) ? "s16i" : "s32i";
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (fits) {
                sb_printf(&ctx->body, "\t%s %s, %s, %" PRId64 "\n", mn, gp_name(src), gp_name(base), disp);
            } else {
                emit_add_imm32(ctx, XT_ASM_TMP, base, disp);
                sb_printf(&ctx->body, "\t%s %s, a8, 0\n", mn, gp_name(src));
            }
            return;
        }

        case MI_RV32_ADD:
            sb_printf(&ctx->body, "\tadd %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_RV32_SUB:
            sb_printf(&ctx->body, "\tsub %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MUL:
            sb_printf(&ctx->body, "\tmull %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIV:
            sb_printf(&ctx->body, "\tquos %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIVU:
            sb_printf(&ctx->body, "\tquou %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REM:
            sb_printf(&ctx->body, "\trems %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REMU:
            sb_printf(&ctx->body, "\tremu %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_AND:
            sb_printf(&ctx->body, "\tand %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_OR:
            sb_printf(&ctx->body, "\tor %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_XOR:
            sb_printf(&ctx->body, "\txor %s, %s, %s\n",
                      gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            const char *mn = (ins->op == MI_RV32_ANDI) ? "and"
                           : (ins->op == MI_RV32_ORI)  ? "or" : "xor";
            emit_li32(ctx, XT_ASM_TMP, (uint32_t)ins->ops[2].u.imm);
            sb_printf(&ctx->body, "\t%s %s, %s, a8\n",
                      mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_SLL:
            sb_printf(&ctx->body, "\tssl %s\n\tsll %s, %s\n",
                      gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_SRL:
            sb_printf(&ctx->body, "\tssr %s\n\tsrl %s, %s\n",
                      gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_SRA:
            sb_printf(&ctx->body, "\tssr %s\n\tsra %s, %s\n",
                      gp_name(ins->ops[2].u.preg), gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_SLLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else {
                sb_printf(&ctx->body, "\tslli %s, %s, %u\n", gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_RV32_SRLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else if (sh <= 15u) {
                sb_printf(&ctx->body, "\tsrli %s, %s, %u\n", gp_name(d), gp_name(s), sh);
            } else {
                sb_printf(&ctx->body, "\textui %s, %s, %u, %u\n", gp_name(d), gp_name(s), sh, 32u - sh);
            }
            return;
        }

        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else {
                sb_printf(&ctx->body, "\tsrai %s, %s, %u\n", gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_RV32_SLT:
        case MI_RV32_SLTU: {
            uint32_t seq = ctx->local_lbl_seq++;
            const char *br = (ins->op == MI_RV32_SLT) ? "blt" : "bltu";
            sb_printf(&ctx->body, "\tmovi a8, 1\n\t%s %s, %s, %sslt_%u\n\tmovi a8, 0\n%sslt_%u:\n\tmov %s, a8\n",
                      br, gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg),
                      lp, seq, lp, seq, gp_name(ins->ops[0].u.preg));
            return;
        }

        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ: {
            uint32_t seq = ctx->local_lbl_seq++;
            const char *br = (ins->op == MI_RV32_SEQZ) ? "beqz" : "bnez";
            sb_printf(&ctx->body, "\tmovi a8, 1\n\t%s %s, %ssz_%u\n\tmovi a8, 0\n%ssz_%u:\n\tmov %s, a8\n",
                      br, gp_name(ins->ops[1].u.preg), lp, seq, lp, seq, gp_name(ins->ops[0].u.preg));
            return;
        }

        case MI_RV32_FENCE:
            sb_puts(&ctx->body, "\tmemw\n");
            return;

        case MI_RV32_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            const char *ldm = (ins->width == 1u) ? "l8ui" : (ins->width == 2u) ? "l16ui" : "l32i";
            const char *stm = (ins->width == 1u) ? "s8i"  : (ins->width == 2u) ? "s16i"  : "s32i";
            sb_puts(&ctx->body, "\tmemw\n");
            sb_printf(&ctx->body, "\t%s %s, %s, 0\n", ldm, gp_name(d), gp_name(p));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: sb_printf(&ctx->body, "\tmov a8, %s\n", gp_name(v)); break;
                case PIR_RMW_ADD:  sb_printf(&ctx->body, "\tadd a8, %s, %s\n", gp_name(d), gp_name(v)); break;
                case PIR_RMW_SUB:  sb_printf(&ctx->body, "\tsub a8, %s, %s\n", gp_name(d), gp_name(v)); break;
                case PIR_RMW_AND:  sb_printf(&ctx->body, "\tand a8, %s, %s\n", gp_name(d), gp_name(v)); break;
                case PIR_RMW_OR:   sb_printf(&ctx->body, "\tor a8, %s, %s\n", gp_name(d), gp_name(v)); break;
                case PIR_RMW_XOR:  sb_printf(&ctx->body, "\txor a8, %s, %s\n", gp_name(d), gp_name(v)); break;
            }
            sb_printf(&ctx->body, "\t%s a8, %s, 0\n\tmemw\n", stm, gp_name(p));
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            const char *ldm = (ins->width == 1u) ? "l8ui" : (ins->width == 2u) ? "l16ui" : "l32i";
            const char *stm = (ins->width == 1u) ? "s8i"  : (ins->width == 2u) ? "s16i"  : "s32i";
            uint32_t seq = ctx->local_lbl_seq++;
            sb_puts(&ctx->body, "\tmemw\n");
            sb_printf(&ctx->body, "\t%s %s, %s, 0\n", ldm, gp_name(d_old), gp_name(p));
            sb_printf(&ctx->body, "\tmovi %s, 0\n", gp_name(d_ok));
            sb_printf(&ctx->body, "\tbne %s, %s, %scas_%u\n", gp_name(d_old), gp_name(exp), lp, seq);
            sb_printf(&ctx->body, "\t%s %s, %s, 0\n", stm, gp_name(des), gp_name(p));
            sb_printf(&ctx->body, "\tmovi %s, 1\n", gp_name(d_ok));
            sb_printf(&ctx->body, "%scas_%u:\n\tmemw\n", lp, seq);
            return;
        }

        case MI_RV32_J:
            sb_printf(&ctx->body, "\tj %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC: {
            MCond cc = ins->ops[0].u.cond;
            const char *a = gp_name(ins->ops[1].u.preg);
            const char *b = gp_name(ins->ops[2].u.preg);
            uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
            uint32_t seq = ctx->local_lbl_seq++;
            /* Emit inverted short branch over 18-bit j (reaches +/-128 KiB). */
            const char *inv_op = "bne";
            const char *lhs = a, *rhs = b;
            switch (cc) {
                case MCOND_EQ: inv_op = "bne";  break;
                case MCOND_NE: inv_op = "beq";  break;
                case MCOND_LT: inv_op = "bge";  break;
                case MCOND_GE: inv_op = "blt";  break;
                case MCOND_GT: inv_op = "bge";  lhs = b; rhs = a; break;
                case MCOND_LE: inv_op = "blt";  lhs = b; rhs = a; break;
                case MCOND_CC: inv_op = "bgeu"; break;
                case MCOND_CS: inv_op = "bltu"; break;
                case MCOND_HI: inv_op = "bgeu"; lhs = b; rhs = a; break;
                case MCOND_LS: inv_op = "bltu"; lhs = b; rhs = a; break;
                case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                case MCOND_P:  case MCOND_NP:
                    inv_op = "bne"; break;
            }
            sb_printf(&ctx->body, "\t%s %s, %s, %sbr_%u\n\tj %sF%u_B%u\n%sbr_%u:\n",
                      inv_op, lhs, rhs, lp, seq, lp, mf->fn_index, tb, lp, seq);
            return;
        }

        case MI_RV32_CALL: {
            const char *sname = ins->ops[0].u.sym.name;
            if (xt_needs_sym_quote(sname)) {
                sb_printf(&ctx->body, "\tcall0 \"%s\"\n", sname);
            } else {
                sb_printf(&ctx->body, "\tcall0 %s\n", sname);
            }
            return;
        }

        case MI_RV32_CALL_IND:
            sb_printf(&ctx->body, "\tcallx0 %s\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg t1  = (idx == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            uint32_t seq = ctx->local_lbl_seq++;
            char jt_lbl[64];
            snprintf(jt_lbl, sizeof(jt_lbl), "%sF%u_JT%u", lp, mf->fn_index, jtid);

            emit_li32(ctx, XT_ASM_TMP, jt->num_entries);
            sb_printf(&ctx->body, "\tbltu %s, a8, %ssw_%u\n\tj %sF%u_B%u\n%ssw_%u:\n",
                      gp_name(idx), lp, seq, lp, mf->fn_index, def_b, lp, seq);
            sb_printf(&ctx->body, "\tslli %s, %s, 2\n", gp_name(t1), gp_name(idx));
            emit_l32r(ctx, XT_ASM_TMP, jt_lbl);
            sb_printf(&ctx->body, "\tadd a8, a8, %s\n\tl32i a8, a8, 0\n\tjx a8\n", gp_name(t1));
            sb_printf(&ctx->body, "\t.p2align 2\n%s:\n", jt_lbl);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                sb_printf(&ctx->body, "\t.word %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_RV32_RET:
            sb_puts(&ctx->body, "\tret\n");
            return;

        case MI_RV32_UNIMP:
            sb_puts(&ctx->body, "\till\n");
            return;

        default:
            pir_asm_unexpected_op("xtensa", ins->op);
    }
}

static bool xt_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir  = blk_redir;
    ctx->cur_fn_idx = mf->fn_index;
    ctx->body.len   = 0u;
    free_literals(ctx);

    /* Buffer the entire function body while collecting backward .literal entries. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) sb_printf(&ctx->body, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_RV32_J && j + 1u == blk->insts.len) {
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_skip[next_b]) next_b++;
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) continue;
            }
            emit_inst(ctx, mf, ins);
        }
    }

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    /* Emit backward literal pool directly before the 4-byte-aligned function entry. */
    if (ctx->lit_len > 0u) {
        fprintf(out, "\t.p2align 2\n\t.literal_position\n");
        for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
            fprintf(out, "\t.literal %sF%u_L%u, %s\n", lp, mf->fn_index, i, ctx->lits[i].expr);
        }
    }
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, xt_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, xt_needs_sym_quote);
    fputs(", @function\n", out);
    fprintf(out, "\t.p2align 2\n");
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, xt_needs_sym_quote);
    fputs(":\n", out);
    if (ctx->body.len > 0u) {
        fwrite(ctx->body.data, 1u, ctx->body.len, out);
    }
    fputs("\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, xt_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, xt_needs_sym_quote);
    fputs("\n\n", out);

    free_literals(ctx);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool xt_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                            const PirTargetSpec *target) {
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, xt_needs_sym_quote);
}

static bool xt_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    bool ok = pir_asm_emit_module_footer(ctx->out, mod, target);
    free_literals(ctx);
    free(ctx->lits);
    free(ctx->body.data);
    ctx->lits      = NULL;
    ctx->body.data = NULL;
    return ok;
}

void pir_xtensa_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    XtAsmCtx *ctx = (XtAsmCtx *)calloc(1u, sizeof(XtAsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = xt_emit_header;
    em->emit_function      = xt_emit_function;
    em->emit_globals       = xt_emit_globals;
    em->emit_module_footer = xt_emit_footer;
}

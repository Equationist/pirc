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
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    uint32_t        local_lbl_seq;
    uint32_t        cur_fn_idx;
    bool            direct_bcc;
    bool            direct_bccz;

    XtStrBuf        body;
    XtLitEntry     *lits;
    uint32_t        lit_len;
    uint32_t        lit_cap;
} XtAsmCtx;

static bool xt_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'a' || name[0] == 'A') && name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 15) return true;
    }
    static const char *const RESERVED[] = { "sp", "sar", "ps" };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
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
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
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

static void emit_inst(XtAsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->base.target;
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

        case MI_RV32_ANDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t mask = (uint32_t)ins->ops[2].u.imm;
            if (mask == 0u) {
                sb_printf(&ctx->body, "\tmovi %s, 0\n", gp_name(d));
                return;
            }
            if (mask == 0xFFFFFFFFu) {
                if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
                return;
            }
            if (mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u) {
                uint32_t k = 0u, m = mask;
                while (m != 0u) { k++; m >>= 1u; }
                sb_printf(&ctx->body, "\textui %s, %s, 0, %u\n", gp_name(d), gp_name(s), k);
                return;
            }
            emit_li32(ctx, XT_ASM_TMP, mask);
            sb_printf(&ctx->body, "\tand %s, %s, a8\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (imm == 0u) {
                if (d != s) sb_printf(&ctx->body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
                return;
            }
            const char *mn = (ins->op == MI_RV32_ORI) ? "or" : "xor";
            emit_li32(ctx, XT_ASM_TMP, imm);
            sb_printf(&ctx->body, "\t%s %s, %s, a8\n", mn, gp_name(d), gp_name(s));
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
            if (ins->aux_id == 1u && sh != 0u) {
                /* 32-bit rotate right: (s >> sh) | (s << (32 - sh)), using a8 as tmp. */
                if (sh <= 15u) {
                    sb_printf(&ctx->body, "\tsrli a8, %s, %u\n", gp_name(s), sh);
                } else {
                    sb_printf(&ctx->body, "\textui a8, %s, %u, %u\n", gp_name(s), sh, 32u - sh);
                }
                sb_printf(&ctx->body, "\tslli %s, %s, %u\n", gp_name(d), gp_name(s), 32u - sh);
                sb_printf(&ctx->body, "\tor %s, %s, a8\n", gp_name(d), gp_name(d));
                return;
            }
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
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (d != a && d != b) {
                sb_printf(&ctx->body, "\tmovi %s, 1\n\t%s %s, %s, %sslt_%u\n\tmovi %s, 0\n%sslt_%u:\n",
                          gp_name(d), br, gp_name(a), gp_name(b), lp, seq, gp_name(d), lp, seq);
            } else {
                sb_printf(&ctx->body, "\tmovi a8, 1\n\t%s %s, %s, %sslt_%u\n\tmovi a8, 0\n%sslt_%u:\n\tmov %s, a8\n",
                          br, gp_name(a), gp_name(b), lp, seq, lp, seq, gp_name(d));
            }
            return;
        }

        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ: {
            uint32_t seq = ctx->local_lbl_seq++;
            const char *br = (ins->op == MI_RV32_SEQZ) ? "beqz" : "bnez";
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                sb_printf(&ctx->body, "\tmovi %s, 1\n\t%s %s, %ssz_%u\n\tmovi %s, 0\n%ssz_%u:\n",
                          gp_name(d), br, gp_name(s), lp, seq, gp_name(d), lp, seq);
            } else {
                sb_printf(&ctx->body, "\tmovi a8, 1\n\t%s %s, %ssz_%u\n\tmovi a8, 0\n%ssz_%u:\n\tmov %s, a8\n",
                          br, gp_name(s), lp, seq, lp, seq, gp_name(d));
            }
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
                case PIR_RMW_NAND:
                    sb_printf(&ctx->body, "\tand a8, %s, %s\n\tneg a8, a8\n\taddi a8, a8, -1\n",
                              gp_name(d), gp_name(v));
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    uint32_t seq = ctx->local_lbl_seq++;
                    const char *br = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? "blt"
                                   : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? "bltu"
                                   : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? "bge" : "bgeu";
                    sb_printf(&ctx->body, "\tmov a8, %s\n\t%s %s, %s, %srmw_%u\n\tmov a8, %s\n%srmw_%u:\n",
                              gp_name(d), br, gp_name(d), gp_name(v), lp, seq, gp_name(v), lp, seq);
                    break;
                }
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
            uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
            bool lhs_z = (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0);
            bool rhs_z = (ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0);

            if (lhs_z || rhs_z) {
                MPReg reg = rhs_z ? ins->ops[1].u.preg : ins->ops[2].u.preg;
                if (lhs_z && !rhs_z) {
                    /* Canonicalize (0 <cc> reg) to (reg <swapped_cc> 0). */
                    switch (cc) {
                        case MCOND_LT: cc = MCOND_GT; break;
                        case MCOND_GT: cc = MCOND_LT; break;
                        case MCOND_LE: cc = MCOND_GE; break;
                        case MCOND_GE: cc = MCOND_LE; break;
                        case MCOND_CC: cc = MCOND_HI; break;
                        case MCOND_HI: cc = MCOND_CC; break;
                        case MCOND_CS: cc = MCOND_LS; break;
                        case MCOND_LS: cc = MCOND_CS; break;
                        case MCOND_EQ: case MCOND_NE:
                        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                        case MCOND_P:  case MCOND_NP:
                            break;
                    }
                }
                /* Normalize unsigned-vs-zero comparisons. */
                if (cc == MCOND_HI) cc = MCOND_NE;
                else if (cc == MCOND_LS) cc = MCOND_EQ;
                else if (cc == MCOND_CC) return; /* reg <u 0 is always false */
                else if (cc == MCOND_CS) {       /* reg >=u 0 is always true */
                    sb_printf(&ctx->body, "\tj %sF%u_B%u\n", lp, mf->fn_index, tb);
                    return;
                }

                const char *dir_z = NULL;
                const char *inv_z = NULL;
                switch (cc) {
                    case MCOND_EQ: dir_z = "beqz"; inv_z = "bnez"; break;
                    case MCOND_NE: dir_z = "bnez"; inv_z = "beqz"; break;
                    case MCOND_LT: dir_z = "bltz"; inv_z = "bgez"; break;
                    case MCOND_GE: dir_z = "bgez"; inv_z = "bltz"; break;
                    case MCOND_GT:
                    case MCOND_LE:
                    case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
                    case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                    case MCOND_P:  case MCOND_NP:
                        break;
                }
                if (dir_z) {
                    if (ctx->direct_bccz) {
                        sb_printf(&ctx->body, "\t%s %s, %sF%u_B%u\n",
                                  dir_z, gp_name(reg), lp, mf->fn_index, tb);
                    } else {
                        uint32_t seq = ctx->local_lbl_seq++;
                        sb_printf(&ctx->body, "\t%s %s, %sbr_%u\n\tj %sF%u_B%u\n%sbr_%u:\n",
                                  inv_z, gp_name(reg), lp, seq, lp, mf->fn_index, tb, lp, seq);
                    }
                    return;
                }
                /* MCOND_GT (reg >s 0 => 0 <s reg) / MCOND_LE (reg <=s 0 => 0 >=s reg). */
                sb_puts(&ctx->body, "\tmovi a8, 0\n");
                const char *d_op = (cc == MCOND_GT) ? "blt" : "bge";
                const char *i_op = (cc == MCOND_GT) ? "bge" : "blt";
                if (ctx->direct_bcc) {
                    sb_printf(&ctx->body, "\t%s a8, %s, %sF%u_B%u\n",
                              d_op, gp_name(reg), lp, mf->fn_index, tb);
                } else {
                    uint32_t seq = ctx->local_lbl_seq++;
                    sb_printf(&ctx->body, "\t%s a8, %s, %sbr_%u\n\tj %sF%u_B%u\n%sbr_%u:\n",
                              i_op, gp_name(reg), lp, seq, lp, mf->fn_index, tb, lp, seq);
                }
                return;
            }

            const char *a = gp_name(ins->ops[1].u.preg);
            const char *b = gp_name(ins->ops[2].u.preg);
            const char *dir_op = "beq";
            const char *inv_op = "bne";
            const char *lhs = a, *rhs = b;
            switch (cc) {
                case MCOND_EQ: dir_op = "beq";  inv_op = "bne";  break;
                case MCOND_NE: dir_op = "bne";  inv_op = "beq";  break;
                case MCOND_LT: dir_op = "blt";  inv_op = "bge";  break;
                case MCOND_GE: dir_op = "bge";  inv_op = "blt";  break;
                case MCOND_GT: dir_op = "blt";  inv_op = "bge";  lhs = b; rhs = a; break;
                case MCOND_LE: dir_op = "bge";  inv_op = "blt";  lhs = b; rhs = a; break;
                case MCOND_CC: dir_op = "bltu"; inv_op = "bgeu"; break;
                case MCOND_CS: dir_op = "bgeu"; inv_op = "bltu"; break;
                case MCOND_HI: dir_op = "bltu"; inv_op = "bgeu"; lhs = b; rhs = a; break;
                case MCOND_LS: dir_op = "bgeu"; inv_op = "bltu"; lhs = b; rhs = a; break;
                case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                case MCOND_P:  case MCOND_NP:
                    dir_op = "beq"; inv_op = "bne"; break;
            }
            if (ctx->direct_bcc) {
                sb_printf(&ctx->body, "\t%s %s, %s, %sF%u_B%u\n",
                          dir_op, lhs, rhs, lp, mf->fn_index, tb);
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                sb_printf(&ctx->body, "\t%s %s, %s, %sbr_%u\n\tj %sF%u_B%u\n%sbr_%u:\n",
                          inv_op, lhs, rhs, lp, seq, lp, mf->fn_index, tb, lp, seq);
            }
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

static bool xt_is_rel_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: case MCOND_NE:
        case MCOND_LT: case MCOND_GE: case MCOND_GT: case MCOND_LE:
        case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
            return true;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return false;
    }
    return false;
}

static uint64_t xt_max_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_SRLI:
            return (ins->aux_id == 1u) ? 9u : 3u;
        case MI_RV32_ADDI:
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI:
        case MI_RV32_SLL:
        case MI_RV32_SRL:
        case MI_RV32_SRA:
            return 6u;
        case MI_RV32_ST:
        case MI_RV32_BCC:
            return 9u;
        case MI_RV32_SLT:
        case MI_RV32_SLTU:
        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ:
            return 12u;
        case MI_RV32_LD:
            return 15u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            return 21u;
        case MI_RV32_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint64_t ne = (jtid < mf->jtables.len) ? (uint64_t)mf->jtables.data[jtid].num_entries : 0u;
            return 30u + ne * 4u;
        }
        default:
            return 3u;
    }
}

static bool xt_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir  = blk_redir;
    ctx->cur_fn_idx = mf->fn_index;
    ctx->body.len   = 0u;
    free_literals(ctx);

    /* Compute per-block conservative upper-bound byte offsets for per-branch direct eligibility. */
    uint64_t *blk_off = nb ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    if (nb && !blk_off) abort();
    uint64_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur_off;
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur_off += xt_max_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    if (blk_off) blk_off[nb] = cur_off;

    /* Buffer the entire function body while collecting backward .literal entries. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) sb_printf(&ctx->body, "%sF%u_B%u:\n", lp, mf->fn_index, b);

        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;

        uint64_t ins_off = blk_off[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];

            /* Branch inversion & fallthrough elision for trailing BCC + J pair. */
            if (ins->op == MI_RV32_BCC && j + 2u == blk->insts.len &&
                blk->insts.data[j + 1u].op == MI_RV32_J) {
                const MInst *jmp = &blk->insts.data[j + 1u];
                uint32_t t_r = redir_blk(ctx, ins->ops[3].u.block_id);
                uint32_t f_r = redir_blk(ctx, jmp->ops[0].u.block_id);
                bool want_inv = (t_r == next_b) || (f_r != next_b && f_r <= b && t_r > b);
                if (want_inv && xt_is_rel_cond(ins->ops[0].u.cond)) {
                    MCond inv_cc = pir_asm_invert_cond(ins->ops[0].u.cond);
                    MInst inv_bcc = *ins;
                    inv_bcc.ops[0] = mop_cond(inv_cc);
                    inv_bcc.ops[3] = mop_block(f_r);
                    uint64_t tb_off = (f_r < nb) ? blk_off[f_r] : cur_off;
                    uint64_t dist = (tb_off >= ins_off) ? (tb_off - ins_off) : (ins_off - tb_off);
                    ctx->direct_bcc  = (dist + 12u <= 120u);
                    ctx->direct_bccz = (dist + 12u <= 2000u);
                    emit_inst(ctx, mf, &inv_bcc);
                    if (t_r != next_b) {
                        sb_printf(&ctx->body, "\tj %sF%u_B%u\n", lp, mf->fn_index, t_r);
                    }
                    break;
                }
            }

            if (ins->op == MI_RV32_J && j + 1u == blk->insts.len) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                    ins_off += xt_max_inst_bytes(mf, ins);
                    continue;
                }
            }
            if (ins->op == MI_RV32_BCC) {
                uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
                uint64_t tb_off = (tb < nb) ? blk_off[tb] : cur_off;
                uint64_t dist = (tb_off >= ins_off) ? (tb_off - ins_off) : (ins_off - tb_off);
                ctx->direct_bcc  = (dist + 12u <= 120u);
                ctx->direct_bccz = (dist + 12u <= 2000u);
            }
            emit_inst(ctx, mf, ins);
            ins_off += xt_max_inst_bytes(mf, ins);
        }
    }
    free(blk_off);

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
    if (mod->dbg_recs.len > 0u) {
        fprintf(out, "%sfunc_begin%u:\n", lp, mf->fn_index);
    }
    fputs("\t.cfi_startproc\n", out);
    if (ctx->body.len > 0u) {
        fwrite(ctx->body.data, 1u, ctx->body.len, out);
    }
    pir_asm_emit_func_epilogue(out, mod, target, mf, xt_needs_sym_quote);
    fputc('\n', out);

    free_literals(ctx);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool xt_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    XtAsmCtx *ctx = (XtAsmCtx *)em->ctx;
    bool ok = pir_asm_emit_module_footer(ctx->base.out, mod, target);
    free_literals(ctx);
    free(ctx->lits);
    free(ctx->body.data);
    ctx->lits      = NULL;
    ctx->lit_cap   = 0u;
    ctx->body.data = NULL;
    ctx->body.len  = 0u;
    ctx->body.cap  = 0u;
    return ok;
}

void pir_xtensa_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    XtAsmCtx *ctx = (XtAsmCtx *)calloc(1u, sizeof(XtAsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, xt_needs_sym_quote, xt_emit_function);
    ctx->base.header_prefix = "# Generated by pirc (Xtensa 32-bit LE Call0 ABI soft-float)\n";
    em->emit_module_footer  = xt_emit_footer;
}

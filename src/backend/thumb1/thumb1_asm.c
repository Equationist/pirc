/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1, 16-bit ISA, soft-float) ELF Assembly Emitter.
 *
 * Consumes MIR produced by pir_thumb2_isel_func + pir_regalloc_run (low regs r0..r6,
 * FP r7, spill scratches r10..r12) + pir_thumb2_frame_lower and emits pure ARMv6-M
 * unified Thumb-1 assembly (.syntax unified, .arch armv6-m, .thumb) compatible with
 * LLVM-MC (clang --target=thumbv6m-none-eabi -mcpu=cortex-m0) and GNU as.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    uint32_t        local_lbl_seq;
    uint32_t        lit_count;
    uint32_t        lit_est_bytes;
    bool            use_far_br;
} T1AsmCtx;

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static bool is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static uint32_t reg_bit(MPReg r) {
    return 1u << (t2_reg_num(r) & 15u);
}

/* Pick a low register from r0..r6 (never r7=FP) avoiding every bit in avoid_mask. */
static MPReg pick_lo(uint32_t avoid_mask) {
    for (uint32_t i = 0u; i < 7u; ++i) {
        if ((avoid_mask & (1u << i)) == 0u) return T2_GP(i);
    }
    return T2_R0;
}

static uint32_t redir_blk(const T1AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void note_bytes(T1AsmCtx *ctx, uint32_t n) {
    if (ctx->lit_count > 0u) ctx->lit_est_bytes += n;
}

static void note_lit(T1AsmCtx *ctx) {
    ctx->lit_count++;
    ctx->lit_est_bytes += 6u;
}

static void emit_push_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    fputs("\tpush ", ctx->base.out);
    pir_asm_arm32_emit_reg_list(ctx->base.out, lo_mask);
    fputc('\n', ctx->base.out);
    note_bytes(ctx, 2u);
}

static void emit_pop_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    fputs("\tpop ", ctx->base.out);
    pir_asm_arm32_emit_reg_list(ctx->base.out, lo_mask);
    fputc('\n', ctx->base.out);
    note_bytes(ctx, 2u);
}

/* Load arbitrary 32-bit immediate into a LOW register (r0..r7). */
static void emit_li32_lo(T1AsmCtx *ctx, MPReg lo, uint32_t val) {
    FILE *out = ctx->base.out;
    const char *d = gp_name(lo);
    if (val <= 255u) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)val);
        note_bytes(ctx, 2u);
    } else if (val >= 0xFFFFFF00u) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)(~val));
        fprintf(out, "\tmvns %s, %s\n", d, d);
        note_bytes(ctx, 4u);
    } else {
        fprintf(out, "\tldr %s, =0x%08" PRIx32 "\n", d, val);
        note_lit(ctx);
    }
}

/* Load arbitrary 32-bit immediate into ANY register (r0..r12). */
static void emit_li32(T1AsmCtx *ctx, MPReg dst, uint32_t val) {
    if (is_lo(dst)) {
        emit_li32_lo(ctx, dst, val);
        return;
    }
    MPReg t = T2_R0;
    emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, val);
    fprintf(ctx->base.out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    emit_pop_mask(ctx, reg_bit(t));
}

/* Flush pending literal pool before the 1020-byte PC-relative LDR limit is approached. */
static void maybe_flush_ltorg(T1AsmCtx *ctx, bool after_uncond) {
    if (ctx->lit_count == 0u || ctx->lit_est_bytes < 420u) return;
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (after_uncond) {
        fprintf(out, "\t.p2align 2\n\t.ltorg\n");
    } else {
        uint32_t seq = ctx->local_lbl_seq++;
        fprintf(out, "\tb %slt_%u\n\t.p2align 2\n\t.ltorg\n%slt_%u:\n", lp, seq, lp, seq);
    }
    ctx->lit_count     = 0u;
    ctx->lit_est_bytes = 0u;
}

/* Adjust SP by arbitrary signed 32-bit immediate without clobbering any allocatable reg. */
static void emit_adj_sp(T1AsmCtx *ctx, int64_t imm) {
    FILE *out = ctx->base.out;
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) return;

    if (s32 > 0 && s32 <= 2032 && (s32 & 3) == 0) {
        int32_t rem = s32;
        while (rem > 0) {
            int32_t step = (rem > 508) ? 508 : rem;
            fprintf(out, "\tadd sp, sp, #%d\n", step);
            note_bytes(ctx, 2u);
            rem -= step;
        }
        return;
    }
    if (s32 < 0 && s32 >= -2032 && ((-s32) & 3) == 0) {
        int32_t rem = -s32;
        while (rem > 0) {
            int32_t step = (rem > 508) ? 508 : rem;
            fprintf(out, "\tsub sp, sp, #%d\n", step);
            note_bytes(ctx, 2u);
            rem -= step;
        }
        return;
    }

    /* Large/arbitrary SP adjustment: stage through r12 (never allocatable) preserving r0. */
    emit_push_mask(ctx, reg_bit(T2_R0));
    emit_li32_lo(ctx, T2_R0, (uint32_t)s32);
    fprintf(out, "\tmov r12, r0\n");
    note_bytes(ctx, 2u);
    emit_pop_mask(ctx, reg_bit(T2_R0));
    fprintf(out, "\tadd sp, sp, r12\n");
    note_bytes(ctx, 2u);
}

/* Emit dst = src + imm for ANY dst, src in r0..r13 and ANY 32-bit imm. */
static void emit_add_imm32(T1AsmCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    FILE *out = ctx->base.out;
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) {
            fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
            note_bytes(ctx, 2u);
        }
        return;
    }
    if (dst == T2_SP && src == T2_SP) {
        emit_adj_sp(ctx, imm);
        return;
    }
    if (src == T2_SP && is_lo(dst) && s32 > 0 && s32 <= 1020 && (s32 & 3) == 0) {
        fprintf(out, "\tadd %s, sp, #%d\n", gp_name(dst), s32);
        note_bytes(ctx, 2u);
        return;
    }
    if (is_lo(dst) && is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            fprintf(out, "\tadds %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
            note_bytes(ctx, 2u);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            fprintf(out, "\tsubs %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
            note_bytes(ctx, 2u);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            fprintf(out, "\tadds %s, #%d\n", gp_name(dst), s32);
            note_bytes(ctx, 2u);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            fprintf(out, "\tsubs %s, #%d\n", gp_name(dst), -s32);
            note_bytes(ctx, 2u);
            return;
        }
        if (dst != src) {
            emit_li32_lo(ctx, dst, (uint32_t)s32);
            fprintf(out, "\tadds %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
            note_bytes(ctx, 2u);
            return;
        }
        MPReg t = pick_lo(reg_bit(dst));
        emit_push_mask(ctx, reg_bit(t));
        emit_li32_lo(ctx, t, (uint32_t)s32);
        fprintf(out, "\tadds %s, %s, %s\n", gp_name(dst), gp_name(dst), gp_name(t));
        note_bytes(ctx, 2u);
        emit_pop_mask(ctx, reg_bit(t));
        return;
    }

    /* High register or SP involved. */
    if (is_lo(dst) && dst != src) {
        emit_li32_lo(ctx, dst, (uint32_t)s32);
        fprintf(out, "\tadd %s, %s\n", gp_name(dst), gp_name(src));
        note_bytes(ctx, 2u);
        return;
    }

    MPReg t = pick_lo(reg_bit(dst) | reg_bit(src));
    int32_t adj = (src == T2_SP) ? (s32 + 4) : s32;
    emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, (uint32_t)adj);
    fprintf(out, "\tadd %s, %s\n", gp_name(t), gp_name(src));
    fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 4u);
    emit_pop_mask(ctx, reg_bit(t));
}

static void emit_t1_cmp_imm(T1AsmCtx *ctx, MPReg lhs, uint32_t imm, uint32_t extra_avoid) {
    FILE *out = ctx->base.out;
    if (is_lo(lhs) && imm <= 255u) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
        note_bytes(ctx, 2u);
        return;
    }
    MPReg t = pick_lo(reg_bit(lhs) | extra_avoid);
    emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, imm);
    fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(t));
    note_bytes(ctx, 2u);
    emit_pop_mask(ctx, reg_bit(t)); /* pop preserves APSR flags */
}

/* Emit a low-reg load [addr_lo] (with optional #imm) + sign-extension if needed. */
static void emit_ld_lo(T1AsmCtx *ctx, MPReg dst_lo, MPReg base_lo, int64_t disp,
                       uint8_t width, bool is_signed) {
    FILE *out = ctx->base.out;
    const char *d = gp_name(dst_lo);
    const char *b = gp_name(base_lo);
    const char *mn = (width == 1u) ? "ldrb" : (width == 2u) ? "ldrh" : "ldr";
    if (disp == 0) {
        fprintf(out, "\t%s %s, [%s]\n", mn, d, b);
    } else {
        fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, d, b, disp);
    }
    note_bytes(ctx, 2u);
    if (is_signed && width == 1u) {
        fprintf(out, "\tsxtb %s, %s\n", d, d);
        note_bytes(ctx, 2u);
    } else if (is_signed && width == 2u) {
        fprintf(out, "\tsxth %s, %s\n", d, d);
        note_bytes(ctx, 2u);
    }
}

/* Emit dst = *(width*)[base + disp] for ANY dst, base in r0..r13 and ANY disp. */
static void emit_load(T1AsmCtx *ctx, MPReg dst, MPReg base, int64_t disp,
                      uint8_t width, bool is_signed) {
    FILE *out = ctx->base.out;
    if (base == T2_SP && is_lo(dst) && width == 4u &&
        disp >= 0 && disp <= 1020 && (disp & 3) == 0) {
        fprintf(out, "\tldr %s, [sp, #%" PRId64 "]\n", gp_name(dst), disp);
        note_bytes(ctx, 2u);
        return;
    }
    if (is_lo(dst) && is_lo(base) && disp >= 0) {
        if ((width == 4u && disp <= 124 && (disp & 3) == 0) ||
            (width == 2u && disp <= 62  && (disp & 1) == 0) ||
            (width == 1u && disp <= 31)) {
            emit_ld_lo(ctx, dst, base, disp, width, is_signed);
            return;
        }
    }

    if (is_lo(dst)) {
        if (dst != base) {
            emit_add_imm32(ctx, dst, base, disp);
            emit_ld_lo(ctx, dst, dst, 0, width, is_signed);
            return;
        }
        MPReg t = pick_lo(reg_bit(dst));
        emit_push_mask(ctx, reg_bit(t));
        emit_add_imm32(ctx, t, base, (base == T2_SP) ? (disp + 4) : disp);
        emit_ld_lo(ctx, dst, t, 0, width, is_signed);
        emit_pop_mask(ctx, reg_bit(t));
        return;
    }

    /* High dst (e.g., spill reload into r10/r11/r12). */
    MPReg t = pick_lo(reg_bit(base));
    int64_t adj_disp = (base == T2_SP) ? (disp + 4) : disp;
    emit_push_mask(ctx, reg_bit(t));
    if (adj_disp == 0 && is_lo(base)) {
        emit_ld_lo(ctx, t, base, 0, width, is_signed);
    } else {
        emit_add_imm32(ctx, t, base, adj_disp);
        emit_ld_lo(ctx, t, t, 0, width, is_signed);
    }
    fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    emit_pop_mask(ctx, reg_bit(t));
}

/* Emit *(width*)[base + disp] = src for ANY src, base in r0..r13 and ANY disp. */
static void emit_store(T1AsmCtx *ctx, MPReg src, MPReg base, int64_t disp, uint8_t width) {
    FILE *out = ctx->base.out;
    const char *mn = (width == 1u) ? "strb" : (width == 2u) ? "strh" : "str";
    if (base == T2_SP && is_lo(src) && width == 4u &&
        disp >= 0 && disp <= 1020 && (disp & 3) == 0) {
        fprintf(out, "\tstr %s, [sp, #%" PRId64 "]\n", gp_name(src), disp);
        note_bytes(ctx, 2u);
        return;
    }
    if (is_lo(src) && is_lo(base) && disp >= 0) {
        if ((width == 4u && disp <= 124 && (disp & 3) == 0) ||
            (width == 2u && disp <= 62  && (disp & 1) == 0) ||
            (width == 1u && disp <= 31)) {
            if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(base));
            else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(src), gp_name(base), disp);
            note_bytes(ctx, 2u);
            return;
        }
    }

    uint32_t avoid = reg_bit(src) | reg_bit(base);
    MPReg ea = pick_lo(avoid);
    avoid |= reg_bit(ea);
    uint32_t save_mask = reg_bit(ea);
    uint32_t n_push = 1u;
    MPReg sv = src;
    if (!is_lo(src)) {
        sv = pick_lo(avoid);
        save_mask |= reg_bit(sv);
        n_push = 2u;
    }
    emit_push_mask(ctx, save_mask);
    if (!is_lo(src)) {
        fprintf(out, "\tmov %s, %s\n", gp_name(sv), gp_name(src));
        note_bytes(ctx, 2u);
    }
    int64_t adj_disp = (base == T2_SP) ? (disp + (int64_t)(n_push * 4u)) : disp;
    if (adj_disp == 0 && is_lo(base)) {
        fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(base));
        note_bytes(ctx, 2u);
    } else {
        emit_add_imm32(ctx, ea, base, adj_disp);
        fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(ea));
        note_bytes(ctx, 2u);
    }
    emit_pop_mask(ctx, save_mask);
}

/* Emit a destructive 2-operand low-reg ALU op: d_lo = a_lo OP b_lo. */
static void emit_alu2_lo(T1AsmCtx *ctx, const char *mn, bool commutative,
                         MPReg d, MPReg a, MPReg b) {
    FILE *out = ctx->base.out;
    if (d == a) {
        if (strcmp(mn, "muls") == 0) {
            fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(b), gp_name(d));
        } else {
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
        }
        note_bytes(ctx, 2u);
    } else if (d != b) {
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(a));
        if (strcmp(mn, "muls") == 0) {
            fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(b), gp_name(d));
        } else {
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
        }
        note_bytes(ctx, 4u);
    } else if (commutative) {
        if (strcmp(mn, "muls") == 0) {
            fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(d));
        } else {
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(a));
        }
        note_bytes(ctx, 2u);
    } else {
        MPReg t = pick_lo(reg_bit(d) | reg_bit(a) | reg_bit(b));
        emit_push_mask(ctx, reg_bit(t));
        fprintf(out, "\tmov %s, %s\n", gp_name(t), gp_name(a));
        fprintf(out, "\t%s %s, %s\n", mn, gp_name(t), gp_name(b));
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(t));
        note_bytes(ctx, 6u);
        emit_pop_mask(ctx, reg_bit(t));
    }
}

/* Marshal arbitrary (possibly high) regs into low regs for 3-op ALU (adds/subs or 2-op destructive). */
static void emit_binop_rr(T1AsmCtx *ctx, const char *mn, bool is_3op, bool commutative,
                          MPReg d, MPReg a, MPReg b) {
    FILE *out = ctx->base.out;
    uint32_t avoid = reg_bit(d) | reg_bit(a) | reg_bit(b);
    uint32_t save_mask = 0u;
    MPReg ld = d, la = a, lb = b;

    if (!is_lo(a)) {
        la = pick_lo(avoid);
        avoid |= reg_bit(la);
        save_mask |= reg_bit(la);
    }
    if (!is_lo(b)) {
        if (b == a) {
            lb = la;
        } else {
            lb = pick_lo(avoid);
            avoid |= reg_bit(lb);
            save_mask |= reg_bit(lb);
        }
    }
    if (!is_lo(d)) {
        if (d == a && !is_lo(a)) {
            ld = la;
        } else if (d == b && !is_lo(b)) {
            ld = lb;
        } else {
            ld = pick_lo(avoid);
            avoid |= reg_bit(ld);
            save_mask |= reg_bit(ld);
        }
    }

    if (save_mask != 0u) emit_push_mask(ctx, save_mask);
    if (!is_lo(a)) {
        fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(a));
        note_bytes(ctx, 2u);
    }
    if (!is_lo(b) && b != a) {
        fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b));
        note_bytes(ctx, 2u);
    }

    if (is_3op) {
        fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(ld), gp_name(la), gp_name(lb));
        note_bytes(ctx, 2u);
    } else {
        emit_alu2_lo(ctx, mn, commutative, ld, la, lb);
    }

    if (!is_lo(d)) {
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
        note_bytes(ctx, 2u);
    }
    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
}

/* Emit unconditional branch to block label (near b or far bx r12). */
static void emit_branch_blk(T1AsmCtx *ctx, const MFunc *mf, uint32_t blk_id) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t tb = redir_blk(ctx, blk_id);
    if (!ctx->use_far_br) {
        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, tb);
        note_bytes(ctx, 2u);
    } else {
        emit_push_mask(ctx, reg_bit(T2_R0));
        fprintf(out, "\tldr r0, =%sF%u_B%u+1\n", lp, mf->fn_index, tb);
        note_lit(ctx);
        fprintf(out, "\tmov r12, r0\n");
        note_bytes(ctx, 2u);
        emit_pop_mask(ctx, reg_bit(T2_R0));
        fprintf(out, "\tbx r12\n");
        note_bytes(ctx, 2u);
    }
}

/* Emit conditional branch to block label using inverted short skip + near/far branch. */
static void emit_cond_branch_blk(T1AsmCtx *ctx, const MFunc *mf, MCond cc, uint32_t blk_id) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    MCond inv = pir_asm_invert_cond(cc);
    uint32_t seq = ctx->local_lbl_seq++;
    fprintf(out, "\tb%s %sbrsk_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
    note_bytes(ctx, 2u);
    emit_branch_blk(ctx, mf, blk_id);
    fprintf(out, "%sbrsk_%u:\n", lp, seq);
}

static void emit_inst(T1AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_T2_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
                note_bytes(ctx, 2u);
            }
            return;
        }

        case MI_T2_SYM_ADDR: {
            MPReg dst = ins->ops[0].u.preg;
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            MPReg lo = is_lo(dst) ? dst : T2_R0;
            if (!is_lo(dst)) emit_push_mask(ctx, reg_bit(lo));
            fprintf(out, "\tldr %s, =", gp_name(lo));
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputc('\n', out);
            note_lit(ctx);
            if (!is_lo(dst)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(lo));
                note_bytes(ctx, 2u);
                emit_pop_mask(ctx, reg_bit(lo));
            }
            return;
        }

        case MI_T2_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                      ins->ops[2].u.imm, ins->width, ins->is_signed);
            return;

        case MI_T2_ST:
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                       ins->ops[2].u.imm, ins->width);
            return;

        case MI_T2_LD_IDX: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg, x = ins->ops[2].u.preg;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh") : "ldr";
            if (is_lo(d) && is_lo(b) && is_lo(x)) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(d), gp_name(b), gp_name(x));
                note_bytes(ctx, 2u);
            } else {
                uint32_t avoid = reg_bit(d) | reg_bit(b) | reg_bit(x);
                uint32_t save_mask = 0u;
                MPReg lb = b, lx = x, ld = d;
                if (!is_lo(b)) { lb = pick_lo(avoid); avoid |= reg_bit(lb); save_mask |= reg_bit(lb); }
                if (!is_lo(x)) { lx = (x == b) ? lb : pick_lo(avoid); if (lx != lb) { avoid |= reg_bit(lx); save_mask |= reg_bit(lx); } }
                if (!is_lo(d)) { ld = pick_lo(avoid); save_mask |= reg_bit(ld); }
                emit_push_mask(ctx, save_mask);
                if (!is_lo(b)) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b)); note_bytes(ctx, 2u); }
                if (!is_lo(x) && x != b) { fprintf(out, "\tmov %s, %s\n", gp_name(lx), gp_name(x)); note_bytes(ctx, 2u); }
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(ld), gp_name(lb), gp_name(lx));
                note_bytes(ctx, 2u);
                if (!is_lo(d)) { fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld)); note_bytes(ctx, 2u); }
                emit_pop_mask(ctx, save_mask);
            }
            return;
        }

        case MI_T2_ST_IDX: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg, x = ins->ops[2].u.preg;
            const char *mn = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            if (is_lo(s) && is_lo(b) && is_lo(x)) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(s), gp_name(b), gp_name(x));
                note_bytes(ctx, 2u);
            } else {
                uint32_t avoid = reg_bit(s) | reg_bit(b) | reg_bit(x);
                uint32_t save_mask = 0u;
                MPReg ls = s, lb = b, lx = x;
                if (!is_lo(s)) { ls = pick_lo(avoid); avoid |= reg_bit(ls); save_mask |= reg_bit(ls); }
                if (!is_lo(b)) { lb = (b == s) ? ls : pick_lo(avoid); if (lb != ls) { avoid |= reg_bit(lb); save_mask |= reg_bit(lb); } }
                if (!is_lo(x)) { lx = (x == s) ? ls : (x == b) ? lb : pick_lo(avoid); if (lx != ls && lx != lb) { save_mask |= reg_bit(lx); } }
                emit_push_mask(ctx, save_mask);
                if (!is_lo(s)) { fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s)); note_bytes(ctx, 2u); }
                if (!is_lo(b) && b != s) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b)); note_bytes(ctx, 2u); }
                if (!is_lo(x) && x != s && x != b) { fprintf(out, "\tmov %s, %s\n", gp_name(lx), gp_name(x)); note_bytes(ctx, 2u); }
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(ls), gp_name(lb), gp_name(lx));
                note_bytes(ctx, 2u);
                emit_pop_mask(ctx, save_mask);
            }
            return;
        }

        case MI_T2_PUSH: {
            /* Mask may contain r0..r7, r8..r11, lr (bit 14).
             * Low regs + lr are pushed first, then high regs r11..r8 staged via r7
             * (r7 is already saved in lo_mask and overwritten by mov r7, sp next). */
            uint32_t mask    = (uint32_t)ins->ops[0].u.imm;
            uint32_t lo_mask = mask & ((1u << 14u) | 0xFFu);
            uint32_t hi_mask = mask & 0x0F00u;
            if (lo_mask != 0u) emit_push_mask(ctx, lo_mask);
            for (int r = 11; r >= 8; --r) {
                if ((hi_mask & (1u << (unsigned)r)) != 0u) {
                    fprintf(out, "\tmov r7, r%d\n\tpush {r7}\n", r);
                    note_bytes(ctx, 4u);
                }
            }
            return;
        }

        case MI_T2_POP: {
            /* Reverse of MI_T2_PUSH: pop high regs r8..r11 via r7, then low regs + pc/lr. */
            uint32_t mask    = (uint32_t)ins->ops[0].u.imm;
            uint32_t hi_mask = mask & 0x0F00u;
            bool     pop_lr  = (mask & (1u << 14u)) != 0u;
            bool     pop_pc  = (mask & (1u << 15u)) != 0u;

            for (int r = 8; r <= 11; ++r) {
                if ((hi_mask & (1u << (unsigned)r)) != 0u) {
                    fprintf(out, "\tpop {r7}\n\tmov r%d, r7\n", r);
                    note_bytes(ctx, 4u);
                }
            }
            if (!pop_lr) {
                uint32_t lo_mask = (mask & 0xFFu) | (pop_pc ? (1u << 15u) : 0u);
                if (lo_mask != 0u) emit_pop_mask(ctx, lo_mask);
            } else {
                /* Variadic epilogue: pop r0..r6, then restore lr via r7 without touching r0..r3. */
                uint32_t r06_mask = mask & 0x7Fu;
                if (r06_mask != 0u) emit_pop_mask(ctx, r06_mask);
                if ((mask & (1u << 7u)) != 0u) {
                    /* Stack top is [sp+0]=saved r7, [sp+4]=saved lr. */
                    fprintf(out, "\tldr r7, [sp, #4]\n\tmov lr, r7\n\tpop {r7}\n\tadd sp, sp, #4\n");
                    note_bytes(ctx, 8u);
                } else {
                    fprintf(out, "\tpush {r7}\n\tldr r7, [sp, #4]\n\tmov lr, r7\n\tpop {r7}\n\tadd sp, sp, #4\n");
                    note_bytes(ctx, 10u);
                }
            }
            return;
        }

        case MI_T2_ADJ_SP:
            emit_adj_sp(ctx, ins->ops[0].u.imm);
            return;

        case MI_T2_ADD:
            emit_binop_rr(ctx, "adds", true, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_T2_SUB:
            emit_binop_rr(ctx, "subs", true, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (is_lo(d) && is_lo(s)) {
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(d), gp_name(s));
                note_bytes(ctx, 2u);
            } else {
                uint32_t avoid = reg_bit(d) | reg_bit(s);
                uint32_t save_mask = 0u;
                MPReg ls = s, ld = d;
                if (!is_lo(s)) { ls = pick_lo(avoid); avoid |= reg_bit(ls); save_mask |= reg_bit(ls); }
                if (!is_lo(d)) { ld = (d == s && !is_lo(s)) ? ls : pick_lo(avoid); if (ld != ls) save_mask |= reg_bit(ld); }
                emit_push_mask(ctx, save_mask);
                if (!is_lo(s)) { fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s)); note_bytes(ctx, 2u); }
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ld), gp_name(ls));
                note_bytes(ctx, 2u);
                if (!is_lo(d)) { fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld)); note_bytes(ctx, 2u); }
                emit_pop_mask(ctx, save_mask);
            }
            return;
        }

        case MI_T2_MUL:
            emit_binop_rr(ctx, "muls", false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_AND:
            emit_binop_rr(ctx, "ands", false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_OR:
            emit_binop_rr(ctx, "orrs", false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_XOR:
            emit_binop_rr(ctx, "eors", false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (is_lo(d) && is_lo(s)) {
                if (ins->op == MI_T2_ANDI && imm == 0xFFu) {
                    fprintf(out, "\tuxtb %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    return;
                }
                if (ins->op == MI_T2_ANDI && imm == 0xFFFFu) {
                    fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    return;
                }
                if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                    fprintf(out, "\tmvns %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    return;
                }
            }
            const char *mn = (ins->op == MI_T2_ANDI) ? "ands"
                           : (ins->op == MI_T2_ORI)  ? "orrs" : "eors";
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            MPReg ti = pick_lo(avoid);
            avoid |= reg_bit(ti);
            uint32_t save_mask = reg_bit(ti);
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                ls = pick_lo(avoid);
                avoid |= reg_bit(ls);
                save_mask |= reg_bit(ls);
            }
            if (!is_lo(d)) {
                ld = (d == s && !is_lo(s)) ? ls : pick_lo(avoid);
                if (ld != ls) save_mask |= reg_bit(ld);
            }
            emit_push_mask(ctx, save_mask);
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            emit_li32_lo(ctx, ti, imm);
            emit_alu2_lo(ctx, mn, true, ld, ls, ti);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
            }
            emit_pop_mask(ctx, save_mask);
            return;
        }

        case MI_T2_SHL:
            emit_binop_rr(ctx, "lsls", false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_LSR:
            emit_binop_rr(ctx, "lsrs", false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_ASR:
            emit_binop_rr(ctx, "asrs", false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                }
                return;
            }
            const char *mn = (ins->op == MI_T2_SHLI) ? "lsls"
                           : (ins->op == MI_T2_LSRI) ? "lsrs" : "asrs";
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            uint32_t save_mask = 0u;
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                ls = pick_lo(avoid);
                avoid |= reg_bit(ls);
                save_mask |= reg_bit(ls);
            }
            if (!is_lo(d)) {
                ld = (d == s && !is_lo(s)) ? ls : pick_lo(avoid);
                if (ld != ls) save_mask |= reg_bit(ld);
            }
            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(ld), gp_name(ls), sh);
            note_bytes(ctx, 2u);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return;
        }

        case MI_T2_EXT: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "sxtb" : "uxtb")
                                                : (ins->is_signed ? "sxth" : "uxth");
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            uint32_t save_mask = 0u;
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                ls = pick_lo(avoid);
                avoid |= reg_bit(ls);
                save_mask |= reg_bit(ls);
            }
            if (!is_lo(d)) {
                ld = (d == s && !is_lo(s)) ? ls : pick_lo(avoid);
                if (ld != ls) save_mask |= reg_bit(ld);
            }
            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(ld), gp_name(ls));
            note_bytes(ctx, 2u);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return;
        }

        case MI_T2_CMP_SET: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            MCond cc = ins->ops[3].u.cond;
            uint32_t seq = ctx->local_lbl_seq++;
            MPReg ld = is_lo(d) ? d : pick_lo(reg_bit(a) | reg_bit(b));
            if (!is_lo(d)) emit_push_mask(ctx, reg_bit(ld));
            fprintf(out, "\tcmp %s, %s\n", gp_name(a), gp_name(b));
            fprintf(out, "\tb%s %scst_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
            fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
            fprintf(out, "\tb %scse_%u\n", lp, seq);
            fprintf(out, "%scst_%u:\n", lp, seq);
            fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
            fprintf(out, "%scse_%u:\n", lp, seq);
            note_bytes(ctx, 12u);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                emit_pop_mask(ctx, reg_bit(ld));
            }
            return;
        }

        case MI_T2_CMPI_SET: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            MCond cc = ins->ops[3].u.cond;
            uint32_t seq = ctx->local_lbl_seq++;
            MPReg ld = is_lo(d) ? d : pick_lo(reg_bit(a));
            if (!is_lo(d)) emit_push_mask(ctx, reg_bit(ld));
            emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
            fprintf(out, "\tb%s %scst_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
            fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
            fprintf(out, "\tb %scse_%u\n", lp, seq);
            fprintf(out, "%scst_%u:\n", lp, seq);
            fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
            fprintf(out, "%scse_%u:\n", lp, seq);
            note_bytes(ctx, 10u);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                emit_pop_mask(ctx, reg_bit(ld));
            }
            return;
        }

        case MI_T2_CMP_SELECT: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            MPReg tv = ins->ops[3].u.preg, fv = ins->ops[4].u.preg;
            MCond cc = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            uint32_t seq = ctx->local_lbl_seq++;
            if (ins->ops[2].kind == MOP_IMM) {
                emit_t1_cmp_imm(ctx, a, (uint32_t)ins->ops[2].u.imm, reg_bit(d) | reg_bit(tv) | reg_bit(fv));
            } else {
                fprintf(out, "\tcmp %s, %s\n", gp_name(a), gp_name(ins->ops[2].u.preg));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\tb%s %sself_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
            if (d != tv) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
            fprintf(out, "\tb %ssele_%u\n", lp, seq);
            fprintf(out, "%sself_%u:\n", lp, seq);
            if (d != fv) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
            fprintf(out, "%ssele_%u:\n", lp, seq);
            note_bytes(ctx, 8u);
            return;
        }

        case MI_T2_SELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            uint32_t seq = ctx->local_lbl_seq++;
            if (is_lo(c)) {
                fprintf(out, "\tcmp %s, #0\n", gp_name(c));
                note_bytes(ctx, 2u);
            } else {
                MPReg t = pick_lo(reg_bit(d) | reg_bit(tv) | reg_bit(fv));
                emit_push_mask(ctx, reg_bit(t));
                fprintf(out, "\tmov %s, %s\n\tcmp %s, #0\n", gp_name(t), gp_name(c), gp_name(t));
                note_bytes(ctx, 4u);
                emit_pop_mask(ctx, reg_bit(t)); /* pop does not alter APSR flags */
            }
            fprintf(out, "\tbeq %sself_%u\n", lp, seq);
            if (d != tv) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
            fprintf(out, "\tb %ssele_%u\n", lp, seq);
            fprintf(out, "%sself_%u:\n", lp, seq);
            if (d != fv) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
            fprintf(out, "%ssele_%u:\n", lp, seq);
            note_bytes(ctx, 8u);
            return;
        }

        case MI_T2_DMB:
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width, false);
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_ST:
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width);
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_RMW: {
            /* Pinned by thumb2_isel: d=r0, p=r1, v=r2 (all low regs).
             * Cortex-M0 lacks ldrex/strex: mask interrupts via PRIMASK + dmb sy. */
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            uint32_t avoid = reg_bit(d) | reg_bit(p) | reg_bit(v);
            MPReg t_pm = pick_lo(avoid); avoid |= reg_bit(t_pm);
            MPReg t_nv = pick_lo(avoid);
            const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            const char *stm = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            emit_push_mask(ctx, reg_bit(t_pm) | reg_bit(t_nv));
            fprintf(out, "\tmrs %s, primask\n\tcpsid i\n\tdmb sy\n", gp_name(t_pm));
            fprintf(out, "\t%s %s, [%s]\n", ldm, gp_name(d), gp_name(p));
            note_bytes(ctx, 12u);
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG:
                    fprintf(out, "\tmov %s, %s\n", gp_name(t_nv), gp_name(v));
                    note_bytes(ctx, 2u);
                    break;
                case PIR_RMW_ADD:
                    fprintf(out, "\tadds %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v));
                    note_bytes(ctx, 2u);
                    break;
                case PIR_RMW_SUB:
                    fprintf(out, "\tsubs %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v));
                    note_bytes(ctx, 2u);
                    break;
                case PIR_RMW_AND:
                    emit_alu2_lo(ctx, "ands", true, t_nv, d, v);
                    break;
                case PIR_RMW_OR:
                    emit_alu2_lo(ctx, "orrs", true, t_nv, d, v);
                    break;
                case PIR_RMW_XOR:
                    emit_alu2_lo(ctx, "eors", true, t_nv, d, v);
                    break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            fprintf(out, "\t%s %s, [%s]\n", stm, gp_name(t_nv), gp_name(p));
            fprintf(out, "\tdmb sy\n\tmsr primask, %s\n", gp_name(t_pm));
            note_bytes(ctx, 10u);
            emit_pop_mask(ctx, reg_bit(t_pm) | reg_bit(t_nv));
            return;
        }

        case MI_T2_ATOMIC_CAS: {
            /* Pinned by thumb2_isel: d_old=r0, d_ok=r1, p=r2, exp=r3, des=r4 (all low regs). */
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t avoid = reg_bit(d_old) | reg_bit(d_ok) | reg_bit(p) | reg_bit(exp) | reg_bit(des);
            MPReg t_pm = pick_lo(avoid);
            const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            const char *stm = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            uint32_t seq = ctx->local_lbl_seq++;
            emit_push_mask(ctx, reg_bit(t_pm));
            fprintf(out, "\tmrs %s, primask\n\tcpsid i\n\tdmb sy\n", gp_name(t_pm));
            fprintf(out, "\t%s %s, [%s]\n", ldm, gp_name(d_old), gp_name(p));
            fprintf(out, "\tcmp %s, %s\n", gp_name(d_old), gp_name(exp));
            fprintf(out, "\tbne %scas_f_%u\n", lp, seq);
            fprintf(out, "\t%s %s, [%s]\n", stm, gp_name(des), gp_name(p));
            fprintf(out, "\tmovs %s, #1\n", gp_name(d_ok));
            fprintf(out, "\tb %scas_e_%u\n", lp, seq);
            fprintf(out, "%scas_f_%u:\n", lp, seq);
            fprintf(out, "\tmovs %s, #0\n", gp_name(d_ok));
            fprintf(out, "%scas_e_%u:\n", lp, seq);
            fprintf(out, "\tdmb sy\n\tmsr primask, %s\n", gp_name(t_pm));
            note_bytes(ctx, 30u);
            emit_pop_mask(ctx, reg_bit(t_pm));
            return;
        }

        case MI_T2_B:
            emit_branch_blk(ctx, mf, ins->ops[0].u.block_id);
            maybe_flush_ltorg(ctx, true);
            return;

        case MI_T2_BC: {
            MCond cc = ins->ops[2].u.cond;
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            note_bytes(ctx, 2u);
            emit_cond_branch_blk(ctx, mf, cc, ins->ops[3].u.block_id);
            return;
        }

        case MI_T2_BCI: {
            MCond cc = ins->ops[2].u.cond;
            emit_t1_cmp_imm(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm, 0u);
            emit_cond_branch_blk(ctx, mf, cc, ins->ops[3].u.block_id);
            return;
        }

        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                uint32_t avoid = reg_bit(lhs);
                MPReg ti = pick_lo(avoid);
                avoid |= reg_bit(ti);
                uint32_t save_mask = reg_bit(ti);
                MPReg la = lhs;
                if (!is_lo(lhs)) { la = pick_lo(avoid); save_mask |= reg_bit(la); }
                emit_push_mask(ctx, save_mask);
                if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
                emit_li32_lo(ctx, ti, imm);
                fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(ti));
                note_bytes(ctx, 2u);
                emit_pop_mask(ctx, save_mask);
            } else {
                MPReg rhs = ins->ops[1].u.preg;
                if (is_lo(lhs) && is_lo(rhs)) {
                    fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(rhs));
                    note_bytes(ctx, 2u);
                } else {
                    uint32_t avoid = reg_bit(lhs) | reg_bit(rhs);
                    uint32_t save_mask = 0u;
                    MPReg la = lhs, lb = rhs;
                    if (!is_lo(lhs)) { la = pick_lo(avoid); avoid |= reg_bit(la); save_mask |= reg_bit(la); }
                    if (!is_lo(rhs)) { lb = (rhs == lhs) ? la : pick_lo(avoid); if (lb != la) save_mask |= reg_bit(lb); }
                    emit_push_mask(ctx, save_mask);
                    if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
                    if (!is_lo(rhs) && rhs != lhs) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(rhs)); note_bytes(ctx, 2u); }
                    fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(lb));
                    note_bytes(ctx, 2u);
                    emit_pop_mask(ctx, save_mask);
                }
            }
            emit_cond_branch_blk(ctx, mf, cc, ins->ops[3].u.block_id);
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            if (is_lo(r)) {
                fprintf(out, "\tcmp %s, #0\n", gp_name(r));
                note_bytes(ctx, 2u);
            } else {
                MPReg t = T2_R0;
                emit_push_mask(ctx, reg_bit(t));
                fprintf(out, "\tmov %s, %s\n\tcmp %s, #0\n", gp_name(t), gp_name(r), gp_name(t));
                note_bytes(ctx, 4u);
                emit_pop_mask(ctx, reg_bit(t));
            }
            emit_cond_branch_blk(ctx, mf, (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ,
                                 ins->ops[1].u.block_id);
            return;
        }

        case MI_T2_CALL:
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
            fputc('\n', out);
            note_bytes(ctx, 4u);
            return;

        case MI_T2_CALL_IND:
            fprintf(out, "\tblx %s\n", gp_name(ins->ops[0].u.preg));
            note_bytes(ctx, 2u);
            return;

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t seq = ctx->local_lbl_seq++;
            MPReg t0 = pick_lo(reg_bit(idx));
            MPReg t1 = pick_lo(reg_bit(idx) | reg_bit(t0));
            uint32_t save_mask = reg_bit(t0) | reg_bit(t1);

            emit_push_mask(ctx, save_mask);
            fprintf(out, "\tmov %s, %s\n", gp_name(t0), gp_name(idx));
            note_bytes(ctx, 2u);
            emit_li32_lo(ctx, t1, jt->num_entries);
            fprintf(out, "\tcmp %s, %s\n", gp_name(t0), gp_name(t1));
            fprintf(out, "\tblo %sswin_%u\n", lp, seq);
            note_bytes(ctx, 4u);
            emit_pop_mask(ctx, save_mask);
            emit_branch_blk(ctx, mf, jt->default_blk);
            fprintf(out, "%sswin_%u:\n", lp, seq);
            fprintf(out, "\tldr %s, =%sF%u_JT%u\n", gp_name(t1), lp, mf->fn_index, jtid);
            note_lit(ctx);
            fprintf(out, "\tlsls %s, %s, #2\n", gp_name(t0), gp_name(t0));
            fprintf(out, "\tldr %s, [%s, %s]\n", gp_name(t0), gp_name(t1), gp_name(t0));
            fprintf(out, "\tmov r12, %s\n", gp_name(t0));
            note_bytes(ctx, 6u);
            emit_pop_mask(ctx, save_mask);
            fprintf(out, "\tbx r12\n");
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "\t.ltorg\n");
            ctx->lit_count     = 0u;
            ctx->lit_est_bytes = 0u;
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u + 1\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_T2_RET:
            fprintf(out, "\tbx lr\n");
            note_bytes(ctx, 2u);
            maybe_flush_ltorg(ctx, true);
            return;

        case MI_T2_TRAP:
            fprintf(out, "\tbl __pir_t2_trap\n");
            note_bytes(ctx, 4u);
            maybe_flush_ltorg(ctx, true);
            return;

        default:
            pir_asm_unexpected_op("thumb1", ins->op);
    }
}

static bool t1_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir     = blk_redir;
    ctx->lit_count     = 0u;
    ctx->lit_est_bytes = 0u;

    /* Estimate total MIR size to decide if 16-bit b (+/-2 KiB) is safe or far bx r12 is needed. */
    uint32_t total_insts = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!blk_skip[b]) total_insts += mf->blocks.data[b].insts.len;
    }
    ctx->use_far_br = (total_insts > 110u || mf->jtables.len > 0u);

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "%", pir_asm_arm32_needs_sym_quote);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_B && j + 1u == blk->insts.len) {
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_skip[next_b]) next_b++;
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
            maybe_flush_ltorg(ctx, false);
        }
    }

    if (ctx->lit_count > 0u) {
        fprintf(out, "\t.p2align 2\n\t.ltorg\n");
        ctx->lit_count     = 0u;
        ctx->lit_est_bytes = 0u;
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_thumb1_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    T1AsmCtx *ctx = (T1AsmCtx *)calloc(1u, sizeof(T1AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, t1_emit_function);
    ctx->base.header_prefix = "@ Generated by pirc (ARM Cortex-M0 / ARMv6-M Thumb-1 soft-float)\n\t.syntax unified\n\t.arch armv6-m\n\t.thumb\n";
}

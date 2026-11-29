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
    FILE                *out;
    const PirTargetSpec *target;
    const uint32_t      *blk_redir;
    uint32_t             local_lbl_seq;
    uint32_t             lit_count;
    uint32_t             lit_est_bytes;
    bool                 use_far_br;
} T1AsmCtx;

static bool t1_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'r' || name[0] == 'R' || name[0] == 's' || name[0] == 'S' ||
         name[0] == 'd' || name[0] == 'D' || name[0] == 'q' || name[0] == 'Q') &&
        name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 31) return true;
    }
    static const char *const RESERVED[] = {
        "sp", "SP", "lr", "LR", "pc", "PC", "ip", "IP", "fp", "FP", "sl", "SL",
        "sb", "SB", "apsr", "APSR", "primask", "PRIMASK", "cpsr", "CPSR"
    };
    for (size_t i = 0u; i < sizeof(RESERVED) / sizeof(RESERVED[0]); ++i) {
        if (strcmp(name, RESERVED[i]) == 0) return true;
    }
    return false;
}

static const char *gp_name(MPReg r) {
    static const char *const N[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"
    };
    return N[t2_reg_num(r) & 15u];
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

static const char *cond_str(MCond c) {
    switch (c) {
        case MCOND_EQ: return "eq";
        case MCOND_NE: return "ne";
        case MCOND_CS: return "hs";
        case MCOND_CC: return "lo";
        case MCOND_MI: return "mi";
        case MCOND_PL: return "pl";
        case MCOND_VS: return "vs";
        case MCOND_VC: return "vc";
        case MCOND_HI: return "hi";
        case MCOND_LS: return "ls";
        case MCOND_GE: return "ge";
        case MCOND_LT: return "lt";
        case MCOND_GT: return "gt";
        case MCOND_LE: return "le";
        case MCOND_P:  return "vs";
        case MCOND_NP: return "vc";
    }
    return "eq";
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

static void emit_reg_list(FILE *out, uint32_t mask) {
    fputc('{', out);
    bool first = true;
    for (uint32_t i = 0u; i < 16u; ++i) {
        if ((mask & (1u << i)) != 0u) {
            if (!first) fputs(", ", out);
            fputs(gp_name(T2_GP(i)), out);
            first = false;
        }
    }
    fputc('}', out);
}

static void emit_push_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    fputs("\tpush ", ctx->out);
    emit_reg_list(ctx->out, lo_mask);
    fputc('\n', ctx->out);
    note_bytes(ctx, 2u);
}

static void emit_pop_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    fputs("\tpop ", ctx->out);
    emit_reg_list(ctx->out, lo_mask);
    fputc('\n', ctx->out);
    note_bytes(ctx, 2u);
}

/* Load arbitrary 32-bit immediate into a LOW register (r0..r7). */
static void emit_li32_lo(T1AsmCtx *ctx, MPReg lo, uint32_t val) {
    FILE *out = ctx->out;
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
    fprintf(ctx->out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    emit_pop_mask(ctx, reg_bit(t));
}

/* Flush pending literal pool before the 1020-byte PC-relative LDR limit is approached. */
static void maybe_flush_ltorg(T1AsmCtx *ctx, bool after_uncond) {
    if (ctx->lit_count == 0u || ctx->lit_est_bytes < 420u) return;
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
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
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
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

/* Emit a low-reg load [addr_lo] (with optional #imm) + sign-extension if needed. */
static void emit_ld_lo(T1AsmCtx *ctx, MPReg dst_lo, MPReg base_lo, int64_t disp,
                       uint8_t width, bool is_signed) {
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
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
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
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
    FILE *out = ctx->out;
    const char *lp = pir_asm_lbl_pfx(ctx->target);
    MCond inv = pir_asm_invert_cond(cc);
    uint32_t seq = ctx->local_lbl_seq++;
    fprintf(out, "\tb%s %sbrsk_%u\n", cond_str(inv), lp, seq);
    note_bytes(ctx, 2u);
    emit_branch_blk(ctx, mf, blk_id);
    fprintf(out, "%sbrsk_%u:\n", lp, seq);
}

static bool t1_emit_header(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    (void)target;
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    fprintf(ctx->out, "@ Generated by pirc (ARM Cortex-M0 / ARMv6-M Thumb-1 soft-float)\n");
    fprintf(ctx->out, "\t.syntax unified\n");
    fprintf(ctx->out, "\t.arch armv6-m\n");
    fprintf(ctx->out, "\t.thumb\n");
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static void emit_inst(T1AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch (ins->op) {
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
            pir_asm_emit_sym(out, target, sname, NULL, t1_needs_sym_quote);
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
            fprintf(out, "\tb%s %scst_%u\n", cond_str(cc), lp, seq);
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
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, t1_needs_sym_quote);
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

        case MI_T2_VPUSH: case MI_T2_VPOP: case MI_T2_MUL_WIDE: case MI_T2_DIV:
        case MI_T2_BITOP: case MI_T2_VLD: case MI_T2_VST: case MI_T2_VMOV_F:
        case MI_T2_LOAD_IMM_FP: case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G: case MI_T2_PACK_S2: case MI_T2_UNPACK_S:
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F: case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_FCMP_SET: case MI_T2_FSELECT:
        case MI_COPY: case MI_PCOPY: case MI_FRAME_ADDR: case MI_LOAD_SLOT: case MI_STORE_SLOT:
        case MI_LOAD_INARG: case MI_INARG_ADDR: case MI_STORE_OUTARG: case MI_COPY_OUTARG_MEM:
        case MI_VA_START: case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOVK: case MI_A64_MOV_RR:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI: case MI_A64_ADDS_RR: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RR: case MI_A64_SUB_RI: case MI_A64_SUBS_RR: case MI_A64_SUBS_RI:
        case MI_A64_ADC: case MI_A64_ADCS: case MI_A64_SBC: case MI_A64_SBCS:
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SMULL: case MI_A64_UMULL: case MI_A64_SMULH: case MI_A64_UMULH:
        case MI_A64_SDIV: case MI_A64_UDIV:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI: case MI_A64_MVN:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW: case MI_A64_UXTB: case MI_A64_UXTH:
        case MI_A64_CMP_RR: case MI_A64_CMP_RI: case MI_A64_CMP_SXTW: case MI_A64_CMP_ASR63:
        case MI_A64_TST_RR: case MI_A64_CSET: case MI_A64_CSEL:
        case MI_A64_LDR: case MI_A64_LDR_REG: case MI_A64_STR: case MI_A64_STR_REG:
        case MI_A64_LDP: case MI_A64_STP: case MI_A64_MOV_SP:
        case MI_A64_SYM_ADDR: case MI_A64_TLS_ADDR:
        case MI_A64_LDAR: case MI_A64_STLR: case MI_A64_DMB:
        case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
        case MI_A64_FMOV_RR: case MI_A64_FMOV_G2F: case MI_A64_FMOV_F2G:
        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL: case MI_A64_FDIV:
        case MI_A64_FNEG: case MI_A64_FABS: case MI_A64_FSQRT:
        case MI_A64_FCMP: case MI_A64_FCSEL: case MI_A64_FCVT:
        case MI_A64_SCVTF: case MI_A64_UCVTF: case MI_A64_FCVTZS: case MI_A64_FCVTZU:
        case MI_A64_VADD: case MI_A64_VSUB: case MI_A64_VMUL:
        case MI_A64_VAND: case MI_A64_VORR: case MI_A64_VEOR: case MI_A64_VMVN:
        case MI_A64_VBSL: case MI_A64_VBIT:
        case MI_A64_VFADD: case MI_A64_VFSUB: case MI_A64_VFMUL: case MI_A64_VFDIV:
        case MI_A64_VFMIN: case MI_A64_VFMAX: case MI_A64_VFNEG:
        case MI_A64_VCMEQ: case MI_A64_VCMGT: case MI_A64_VCMGE: case MI_A64_VCMHI: case MI_A64_VCMHS:
        case MI_A64_VFCMEQ: case MI_A64_VFCMGT: case MI_A64_VFCMGE:
        case MI_A64_VDUP_GP: case MI_A64_VDUP_LANE: case MI_A64_VUMOV: case MI_A64_VFMOV_LANE:
        case MI_A64_VINS_GP: case MI_A64_VINS_LANE: case MI_A64_VSHL_S: case MI_A64_VSHL_U:
        case MI_A64_VNEG: case MI_A64_VCNT: case MI_A64_VADDV:
        case MI_A64_VSCVTF: case MI_A64_VUCVTF: case MI_A64_VFCVTZS: case MI_A64_VFCVTZU:
        case MI_A64_B: case MI_A64_BCOND: case MI_A64_CBZ: case MI_A64_CBNZ:
        case MI_A64_BL: case MI_A64_BLR: case MI_A64_SWITCH_TBL: case MI_A64_RET: case MI_A64_UDF:
        case MI_X64_MOV_RR: case MI_X64_MOV_RI: case MI_X64_MOVSX: case MI_X64_MOVZX:
        case MI_X64_MOV_RM: case MI_X64_MOV_RM_IDX: case MI_X64_MOV_MR: case MI_X64_MOV_MR_IDX:
        case MI_X64_LEA: case MI_X64_LEA_IDX: case MI_X64_PUSH: case MI_X64_POP:
        case MI_X64_MOV_RSP: case MI_X64_SYM_ADDR: case MI_X64_TLS_ADDR:
        case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
        case MI_X64_ADC_RR: case MI_X64_SBB_RR: case MI_X64_IMUL_RR: case MI_X64_IMUL_RRI:
        case MI_X64_MUL_1: case MI_X64_IMUL_1: case MI_X64_CQO: case MI_X64_IDIV: case MI_X64_DIV:
        case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR: case MI_X64_OR_RI:
        case MI_X64_XOR_RR: case MI_X64_XOR_RI: case MI_X64_NEG: case MI_X64_NOT:
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI: case MI_X64_ROR_RI:
        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL: case MI_X64_ROR_CL:
        case MI_X64_BSR: case MI_X64_BSF: case MI_X64_BSWAP:
        case MI_X64_CMP_RR: case MI_X64_CMP_RI: case MI_X64_TEST_RR: case MI_X64_TEST_RI:
        case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_MFENCE: case MI_X64_ATOMIC_RMW: case MI_X64_ATOMIC_CAS:
        case MI_X64_MOVX_RR: case MI_X64_MOVX_RM: case MI_X64_MOVX_RM_IDX:
        case MI_X64_MOVX_MR: case MI_X64_MOVX_MR_IDX: case MI_X64_MOV_G2X: case MI_X64_MOV_X2G:
        case MI_X64_ADDSS: case MI_X64_ADDSD: case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD: case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD: case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS: case MI_X64_CVTSI2SS: case MI_X64_CVTSI2SD:
        case MI_X64_CVTTSS2SI: case MI_X64_CVTTSD2SI:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PMULLW: case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_MINPS: case MI_X64_MINPD: case MI_X64_MAXPS: case MI_X64_MAXPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD:
        case MI_X64_CMPPS: case MI_X64_CMPPD: case MI_X64_PSHUFD:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKLDQ: case MI_X64_PUNPCKLQDQ:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ:
        case MI_X64_JMP: case MI_X64_JCC: case MI_X64_CALL: case MI_X64_CALL_IND:
        case MI_X64_SWITCH_TBL: case MI_X64_RET: case MI_X64_UD2:
        case MI_RV32_LI: case MI_RV32_MV: case MI_RV32_SYM_ADDR: case MI_RV32_TLS_ADDR:
        case MI_RV32_LD: case MI_RV32_ST: case MI_RV32_FLD: case MI_RV32_FST: case MI_RV32_MOV_SP:
        case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB:
        case MI_RV32_MUL: case MI_RV32_MULH: case MI_RV32_MULHU:
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM: case MI_RV32_REMU:
        case MI_RV32_AND: case MI_RV32_ANDI: case MI_RV32_OR: case MI_RV32_ORI:
        case MI_RV32_XOR: case MI_RV32_XORI:
        case MI_RV32_SLL: case MI_RV32_SLLI: case MI_RV32_SRL: case MI_RV32_SRLI:
        case MI_RV32_SRA: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTI: case MI_RV32_SLTU: case MI_RV32_SLTIU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
        case MI_RV32_FENCE: case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FMV_RR: case MI_RV32_FMV_W_X: case MI_RV32_FMV_X_W: case MI_RV32_LOAD_IMM_F64:
        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL: case MI_RV32_FDIV:
        case MI_RV32_FNEG: case MI_RV32_FABS: case MI_RV32_FSQRT:
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
        case MI_RV32_J: case MI_RV32_BCC: case MI_RV32_CALL: case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL: case MI_RV32_RET: case MI_RV32_UNIMP:
        case MI_PPC_LI: case MI_PPC_MR: case MI_PPC_SYM_ADDR: case MI_PPC_TLS_ADDR:
        case MI_PPC_LD: case MI_PPC_ST: case MI_PPC_STWU: case MI_PPC_FLD: case MI_PPC_FST:
        case MI_PPC_MOV_SP: case MI_PPC_MFLR: case MI_PPC_MTLR:
        case MI_PPC_ADD: case MI_PPC_ADDI: case MI_PPC_SUB:
        case MI_PPC_MULLW: case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW: case MI_PPC_DIVWU:
        case MI_PPC_AND: case MI_PPC_ANDI: case MI_PPC_OR: case MI_PPC_ORI:
        case MI_PPC_XOR: case MI_PPC_XORI:
        case MI_PPC_SLW: case MI_PPC_SLWI: case MI_PPC_SRW: case MI_PPC_SRWI:
        case MI_PPC_SRAW: case MI_PPC_SRAWI: case MI_PPC_EXTSB: case MI_PPC_EXTSH:
        case MI_PPC_CMPW: case MI_PPC_CMPWI: case MI_PPC_CMPLW: case MI_PPC_CMPLWI:
        case MI_PPC_SETCC:
        case MI_PPC_SYNC: case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
        case MI_PPC_FMR: case MI_PPC_LOAD_IMM_FP:
        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
        case MI_PPC_FNEG: case MI_PPC_FABS: case MI_PPC_FSQRT:
        case MI_PPC_FRSP: case MI_PPC_FCMPU: case MI_PPC_FCTIWZ:
        case MI_PPC_B: case MI_PPC_BC: case MI_PPC_CALL: case MI_PPC_CALL_IND:
        case MI_PPC_SWITCH_TBL: case MI_PPC_RET: case MI_PPC_TRAP:
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_LD: case MI_AVR_ST: case MI_AVR_PUSH: case MI_AVR_POP:
        case MI_AVR_IN_SP: case MI_AVR_OUT_SP: case MI_AVR_ADJ_SP:
        case MI_AVR_ADD: case MI_AVR_ADDI: case MI_AVR_SUB: case MI_AVR_MUL: case MI_AVR_MUL_WIDE:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI: case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHL: case MI_AVR_SHLI: case MI_AVR_SHR: case MI_AVR_SHRI: case MI_AVR_SAR: case MI_AVR_SARI:
        case MI_AVR_SEXT8: case MI_AVR_ZEXT8: case MI_AVR_CMP_SET: case MI_AVR_SELECT:
        case MI_AVR_ATOMIC_LD: case MI_AVR_ATOMIC_ST: case MI_AVR_ATOMIC_RMW: case MI_AVR_ATOMIC_CAS:
        case MI_AVR_JMP: case MI_AVR_BR_NZ: case MI_AVR_BR_Z: case MI_AVR_BR_CMP:
        case MI_AVR_CALL: case MI_AVR_ICALL: case MI_AVR_SWITCH_TBL: case MI_AVR_RET: case MI_AVR_TRAP:
            fprintf(stderr, "pirc: Thumb-1 asm emitter encountered unsupported opcode %u\n", (unsigned)ins->op);
            abort();
    }
}

static bool t1_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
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

    pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    pir_asm_emit_linkage(out, target, mf->pir_fn->linkage, mf->pir_fn->name, t1_needs_sym_quote);
    fputs("\t.type ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, t1_needs_sym_quote);
    fputs(", %function\n", out);
    fprintf(out, "\t.p2align 1\n");
    fprintf(out, "\t.thumb_func\n");
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, t1_needs_sym_quote);
    fputs(":\n\t.cfi_startproc\n", out);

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

    fputs("\t.cfi_endproc\n\t.size ", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, t1_needs_sym_quote);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, mf->pir_fn->name, NULL, t1_needs_sym_quote);
    fputs("\n\n", out);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool t1_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                            const PirTargetSpec *target) {
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, t1_needs_sym_quote);
}

static bool t1_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_thumb1_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    T1AsmCtx *ctx = (T1AsmCtx *)calloc(1u, sizeof(T1AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = t1_emit_header;
    em->emit_function      = t1_emit_function;
    em->emit_globals       = t1_emit_globals;
    em->emit_module_footer = t1_emit_footer;
}

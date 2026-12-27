/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
#include "backend/thumb1/thumb1_common.h"
#include "target/target.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    bool           *blk_skip;
    const uint32_t *blk_off;
    const uint32_t *blk_size;
    const bool     *blk_in_loop;
    uint32_t       *actual_blk_est;
    uint32_t        cur_blk;
    uint32_t        local_lbl_seq;
    uint32_t        lit_count;
    uint32_t        lit_est_bytes;
    uint32_t        cur_emitted_bytes;
    uint32_t        saved_lo_mask;   /* bits 4..6 of callee-saved low regs pushed in prologue */
    uint32_t        cur_live_after;  /* GP r0..r15 liveness mask immediately after current emitted op */
    bool            has_fixed_fp;    /* r7 == sp + local_frame_size across body */
    bool            fp_sp_valid;     /* true when sp - r7 == cur_sp_from_fp at current point */
    int64_t         cur_sp_from_fp;  /* current (sp - r7), typically -local_frame_size */
    MPReg           last_z_reg;      /* low reg whose Z flag is currently valid in APSR, or MREG_NONE */
    bool            last_nz_signed;  /* true if N flag also reflects signedness (V unaffected/0) */
    uint8_t         hi_alias[16];    /* if < 8, low reg holding identical value to high reg r */
    const char     *lo_sym[8];       /* known symbol address in low reg r (non-TLS, non-GOT), or NULL */
    int64_t         lo_sym_off[8];   /* addend for lo_sym[r] */
    uint16_t        val_u8;          /* bit r=1 if r0..r15 provably in [0, 255] */
    uint16_t        val_u16;         /* bit r=1 if r0..r15 provably in [0, 65535] */
    uint16_t        val_nz;          /* bit r=1 if r0..r15 provably != 0 */
} T1AsmCtx;

static void inv_cache(T1AsmCtx *ctx) {
    memset(ctx->hi_alias, 0xFF, sizeof(ctx->hi_alias));
    memset(ctx->lo_sym, 0, sizeof(ctx->lo_sym));
    ctx->val_u8  = 0u;
    ctx->val_u16 = 0u;
    ctx->val_nz  = 0u;
}

static void inv_cache_reg(T1AsmCtx *ctx, MPReg r) {
    uint32_t rn = t2_reg_num(r) & 15u;
    if (rn < 16u) {
        uint16_t bm = (uint16_t)(1u << rn);
        ctx->val_u8  &= (uint16_t)~bm;
        ctx->val_u16 &= (uint16_t)~bm;
        ctx->val_nz  &= (uint16_t)~bm;
    }
    if (rn < 8u) {
        ctx->lo_sym[rn] = NULL;
        for (uint32_t h = 8u; h < 13u; ++h) {
            if (ctx->hi_alias[h] == rn) ctx->hi_alias[h] = 0xFFu;
        }
    } else if (rn < 16u) {
        ctx->hi_alias[rn] = 0xFFu;
    }
}

static void set_hi_alias(T1AsmCtx *ctx, MPReg hi, MPReg lo) {
    uint32_t hn = t2_reg_num(hi) & 15u;
    uint32_t ln = t2_reg_num(lo) & 15u;
    if (hn >= 8u && hn < 13u && ln < 8u) {
        ctx->hi_alias[hn] = (uint8_t)ln;
    }
}

static MPReg resolve_hi_alias(const T1AsmCtx *ctx, MPReg r) {
    uint32_t rn = t2_reg_num(r) & 15u;
    if (rn >= 8u && rn < 13u && ctx->hi_alias[rn] < 8u) {
        return T2_GP(ctx->hi_alias[rn]);
    }
    return r;
}

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static bool is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static uint32_t reg_bit(MPReg r) {
    return (r < 16u) ? (1u << (t2_reg_num(r) & 15u)) : 0u;
}

static void inv_flags(T1AsmCtx *ctx) {
    ctx->last_z_reg     = MREG_NONE;
    ctx->last_nz_signed = false;
}

static void set_z_flag(T1AsmCtx *ctx, MPReg r, bool nz_signed) {
    if (is_lo(r)) {
        ctx->last_z_reg     = r;
        ctx->last_nz_signed = nz_signed;
    } else {
        inv_flags(ctx);
    }
}

/* Pick a low register from r0..r6 (never r7=FP) avoiding avoid_mask.
 * Prefers a provably dead register wrt live_mask (no push/pop needed); falls back to pushing one. */
static MPReg pick_scratch_lo_with_live(const T1AsmCtx *ctx, uint32_t avoid_mask,
                                       uint32_t live_mask, bool *out_need_push) {
    uint32_t lim = ctx->has_fixed_fp ? 7u : 8u;
    for (uint32_t i = 0u; i < lim; ++i) {
        uint32_t bit = 1u << i;
        if ((avoid_mask & bit) != 0u) continue;
        if ((live_mask & bit) != 0u) continue;
        if (i >= 4u && (ctx->saved_lo_mask & bit) == 0u) continue;
        *out_need_push = false;
        return T2_GP(i);
    }
    for (uint32_t i = 0u; i < lim; ++i) {
        if ((avoid_mask & (1u << i)) == 0u) {
            *out_need_push = true;
            return T2_GP(i);
        }
    }
    *out_need_push = true;
    return T2_R0;
}

static MPReg pick_scratch_lo(const T1AsmCtx *ctx, uint32_t avoid_mask, bool *out_need_push) {
    return pick_scratch_lo_with_live(ctx, avoid_mask, ctx->cur_live_after, out_need_push);
}

static bool is_clobberable_lo(const T1AsmCtx *ctx, MPReg r) {
    uint32_t rn = t2_reg_num(r) & 15u;
    uint32_t lim = ctx->has_fixed_fp ? 7u : 8u;
    if (rn >= lim) return false;
    if (rn >= 4u && (ctx->saved_lo_mask & (1u << rn)) == 0u) return false;
    return true;
}

static bool is_dead_clobberable_lo(const T1AsmCtx *ctx, MPReg r) {
    if (!is_clobberable_lo(ctx, r)) return false;
    return (ctx->cur_live_after & reg_bit(r)) == 0u;
}

static bool t1_can_subst_hi_def_any(const MInst *ins, MPReg hi) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id != 0u) return false;
    bool op_ok = (ins->op == MI_T2_LI || ins->op == MI_T2_MOV || ins->op == MI_T2_LD ||
                  ins->op == MI_T2_LD_IDX || ins->op == MI_T2_SYM_ADDR ||
                  ins->op == MI_T2_ADD || ins->op == MI_T2_SUB || ins->op == MI_T2_MUL ||
                  ins->op == MI_T2_AND || ins->op == MI_T2_OR || ins->op == MI_T2_XOR ||
                  ins->op == MI_T2_SHL || ins->op == MI_T2_LSR || ins->op == MI_T2_ASR ||
                  ins->op == MI_T2_ADDI || ins->op == MI_T2_ANDI || ins->op == MI_T2_ORI ||
                  ins->op == MI_T2_XORI || ins->op == MI_T2_SHLI || ins->op == MI_T2_LSRI ||
                  ins->op == MI_T2_ASRI || ins->op == MI_T2_EXT || ins->op == MI_T2_NEG ||
                  ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET ||
                  ins->op == MI_T2_SELECT || ins->op == MI_T2_CMP_SELECT);
    if (!op_ok) return false;
    if (ins->op == MI_T2_MOV && ins->op_count >= 2u &&
        ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == hi) {
        return false;
    }
    if (ins->op_count < 1u || ins->ops[0].kind != MOP_PREG ||
        !ins->ops[0].is_def || ins->ops[0].is_use || ins->ops[0].u.preg != hi) {
        return false;
    }
    for (uint8_t k = 1u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) return false;
    }
    return true;
}

static bool t1_can_subst_hi_use_ext(const MInst *ins, MPReg hi) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id != 0u) return false;
    if (t1_can_subst_hi_use(ins, hi)) return true;
    if (ins->op == MI_T2_SELECT || ins->op == MI_T2_CMP_SELECT) {
        bool found = false;
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == hi) {
                if (ins->ops[k].is_def) return false;
                found = true;
            }
        }
        return found;
    }
    return false;
}

static bool t1_can_subst_hi_rmw_ext(const MInst *ins, MPReg hi) {
    if (t1_can_subst_hi_rmw(ins, hi)) {
        if (ins->ops[0].is_use) return false;
        for (uint8_t k = 1u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) return false;
        }
        return true;
    }
    if (ins->op == MI_T2_SELECT || ins->op == MI_T2_CMP_SELECT) {
        if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG ||
            !ins->ops[0].is_def || ins->ops[0].is_use || ins->ops[0].u.preg != hi) {
            return false;
        }
        bool has_use = false;
        for (uint8_t k = 1u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG) {
                if (ins->ops[k].is_def) return false;
                if (ins->ops[k].u.preg == hi && ins->ops[k].is_use) has_use = true;
            }
        }
        return has_use;
    }
    return false;
}

static bool t1_inst_blocks_hi_span(const MInst *ck) {
    if (ck->is_call) return true;
    if (ck->op == MI_T2_CALL || ck->op == MI_T2_CALL_IND ||
        ck->op == MI_T2_PUSH || ck->op == MI_T2_POP || ck->op == MI_T2_ADJ_SP ||
        ck->op == MI_T2_RET || ck->op == MI_T2_TRAP || ck->op == MI_T2_B ||
        ck->op == MI_T2_SWITCH_TBL || ck->op == MI_T2_DMB ||
        ck->op == MI_T2_ATOMIC_LD || ck->op == MI_T2_ATOMIC_ST ||
        ck->op == MI_T2_ATOMIC_RMW || ck->op == MI_T2_ATOMIC_CAS) {
        return true;
    }
    if ((ck->op == MI_T2_ADD || ck->op == MI_T2_SUB) && ck->aux_id != 0u) return true;
    if (ck->op == MI_T2_BC && ck->aux_id != 0u) return true;
    if (ck->op == MI_T2_MOV && ck->op_count >= 1u && ck->ops[0].kind == MOP_PREG &&
        (ck->ops[0].u.preg == T2_SP || ck->ops[0].u.preg == T2_FP_REG)) {
        return true;
    }
    return false;
}

static uint32_t redir_blk(const T1AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void note_bytes(T1AsmCtx *ctx, uint32_t n) {
    ctx->cur_emitted_bytes += n;
    if (ctx->lit_count > 0u) ctx->lit_est_bytes += n;
}

static void note_lit(T1AsmCtx *ctx) {
    ctx->cur_emitted_bytes += 2u;
    ctx->lit_count++;
    ctx->lit_est_bytes += 6u;
}

static void emit_push_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    inv_cache(ctx);
    fputs("\tpush ", ctx->base.out);
    pir_asm_arm32_emit_reg_list(ctx->base.out, lo_mask);
    fputc('\n', ctx->base.out);
    note_bytes(ctx, 2u);
}

static void emit_pop_mask(T1AsmCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    inv_cache(ctx);
    fputs("\tpop ", ctx->base.out);
    pir_asm_arm32_emit_reg_list(ctx->base.out, lo_mask);
    fputc('\n', ctx->base.out);
    note_bytes(ctx, 2u);
}

/* Rewrite [r7, #disp] to [sp, #sp_disp] when r7 - sp is statically known and sp_disp fits. */
static bool rewrite_fp_to_sp(const T1AsmCtx *ctx, MPReg *base, int64_t *disp, uint8_t width) {
    if (!ctx->fp_sp_valid || *base != T2_FP_REG) return false;
    int64_t sp_disp = *disp - ctx->cur_sp_from_fp;
    if (width == 4u) {
        if (sp_disp >= 0 && sp_disp <= 1020 && (sp_disp & 3) == 0) {
            *base = T2_SP;
            *disp = sp_disp;
            return true;
        }
    } else if (sp_disp >= 0 && sp_disp <= 1023) {
        *base = T2_SP;
        *disp = sp_disp;
        return true;
    }
    return false;
}

/* Load arbitrary 32-bit immediate into a LOW register (r0..r7).
 * Note: movs/mvns set flags; ldr =imm preserves flags. */
static void emit_li32_lo(T1AsmCtx *ctx, MPReg lo, uint32_t val) {
    FILE *out = ctx->base.out;
    const char *d = gp_name(lo);
    inv_cache_reg(ctx, lo);
    if (val <= 255u) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)val);
        note_bytes(ctx, 2u);
        set_z_flag(ctx, lo, true);
    } else if (val >= 0xFFFFFF00u) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)(~val));
        fprintf(out, "\tmvns %s, %s\n", d, d);
        note_bytes(ctx, 4u);
        set_z_flag(ctx, lo, true);
    } else if (pir_arm_has_movw_movt(ctx->base.target)) {
        uint16_t l16 = (uint16_t)(val & 0xFFFFu);
        uint16_t h16 = (uint16_t)((val >> 16u) & 0xFFFFu);
        fprintf(out, "\tmovw %s, #%u\n", d, (unsigned)l16);
        note_bytes(ctx, 4u);
        if (h16 != 0u) {
            fprintf(out, "\tmovt %s, #%u\n", d, (unsigned)h16);
            note_bytes(ctx, 4u);
        }
        if (ctx->last_z_reg == lo) inv_flags(ctx);
    } else {
        fprintf(out, "\tldr %s, =0x%08" PRIx32 "\n", d, val);
        note_lit(ctx);
        if (ctx->last_z_reg == lo) inv_flags(ctx);
    }
}

/* Load arbitrary 32-bit immediate into ANY register (r0..r12). */
static void emit_li32(T1AsmCtx *ctx, MPReg dst, uint32_t val) {
    if (is_lo(dst)) {
        emit_li32_lo(ctx, dst, val);
        return;
    }
    if (pir_arm_has_movw_movt(ctx->base.target)) {
        inv_cache_reg(ctx, dst);
        FILE *out = ctx->base.out;
        const char *d = gp_name(dst);
        uint16_t l16 = (uint16_t)(val & 0xFFFFu);
        uint16_t h16 = (uint16_t)((val >> 16u) & 0xFFFFu);
        fprintf(out, "\tmovw %s, #%u\n", d, (unsigned)l16);
        note_bytes(ctx, 4u);
        if (h16 != 0u) {
            fprintf(out, "\tmovt %s, #%u\n", d, (unsigned)h16);
            note_bytes(ctx, 4u);
        }
        return;
    }
    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, reg_bit(dst), &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, val);
    fprintf(ctx->base.out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    inv_flags(ctx);
}

/* Flush pending literal pool before the 1020-byte PC-relative LDR limit is approached.
 * After an unconditional branch/return (after_uncond == true), flushing costs zero
 * runtime instructions so flush eagerly. Inside a loop block when !after_uncond,
 * avoid emitting `b .lt` over a pool unless genuinely close to the 1020-byte limit. */
static void maybe_flush_ltorg(T1AsmCtx *ctx, bool after_uncond) {
    if (ctx->lit_count == 0u) return;
    if (!after_uncond) {
        bool in_loop = (ctx->blk_in_loop != NULL && ctx->blk_in_loop[ctx->cur_blk]);
        uint32_t limit = in_loop ? 640u : 480u;
        if (ctx->lit_est_bytes < limit) return;
    }
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (after_uncond) {
        fprintf(out, "\t.p2align 2\n\t.ltorg\n");
    } else {
        uint32_t seq = ctx->local_lbl_seq++;
        fprintf(out, "\tb %slt_%u\n\t.p2align 2\n\t.ltorg\n%slt_%u:\n", lp, seq, lp, seq);
    }
    ctx->cur_emitted_bytes += ctx->lit_count * 4u + 4u;
    ctx->lit_count          = 0u;
    ctx->lit_est_bytes      = 0u;
}

/* Adjust SP by arbitrary signed 32-bit immediate without clobbering any live reg. */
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

    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, 0u, &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, (uint32_t)s32);
    fprintf(out, "\tmov r12, %s\n", gp_name(t));
    note_bytes(ctx, 2u);
    inv_cache_reg(ctx, T2_R12);
    if (need_push) emit_pop_mask(ctx, reg_bit(t));
    fprintf(out, "\tadd sp, sp, r12\n");
    note_bytes(ctx, 2u);
    inv_flags(ctx);
}

/* Emit dst = src + imm for ANY dst, src in r0..r13 and ANY 32-bit imm. */
static void emit_add_imm32(T1AsmCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    FILE *out = ctx->base.out;
    if (src == T2_FP_REG && dst != T2_SP) {
        rewrite_fp_to_sp(ctx, &src, &imm, 4u);
    }
    src = resolve_hi_alias(ctx, src);
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) {
            fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, dst);
            if (!is_lo(dst) && is_lo(src)) set_hi_alias(ctx, dst, src);
            else if (is_lo(dst) && !is_lo(src)) set_hi_alias(ctx, src, dst);
            if (ctx->last_z_reg == dst) inv_flags(ctx);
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
        inv_cache_reg(ctx, dst);
        if (ctx->last_z_reg == dst) inv_flags(ctx);
        return;
    }
    if (is_lo(dst) && is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            fprintf(out, "\tadds %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            fprintf(out, "\tsubs %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            fprintf(out, "\tadds %s, #%d\n", gp_name(dst), s32);
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            fprintf(out, "\tsubs %s, #%d\n", gp_name(dst), -s32);
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst != src) {
            emit_li32_lo(ctx, dst, (uint32_t)s32);
            fprintf(out, "\tadds %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
            note_bytes(ctx, 2u);
            set_z_flag(ctx, dst, false);
            return;
        }
        bool need_push = false;
        MPReg t = pick_scratch_lo(ctx, reg_bit(dst), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(t));
        emit_li32_lo(ctx, t, (uint32_t)s32);
        fprintf(out, "\tadds %s, %s, %s\n", gp_name(dst), gp_name(dst), gp_name(t));
        note_bytes(ctx, 2u);
        inv_cache_reg(ctx, dst);
        if (need_push) emit_pop_mask(ctx, reg_bit(t));
        set_z_flag(ctx, dst, false);
        return;
    }

    /* High register or SP involved. */
    if (is_lo(dst) && dst != src) {
        emit_li32_lo(ctx, dst, (uint32_t)s32);
        fprintf(out, "\tadd %s, %s\n", gp_name(dst), gp_name(src));
        note_bytes(ctx, 2u);
        inv_flags(ctx);
        return;
    }

    if (is_lo(src) && is_dead_clobberable_lo(ctx, src) && s32 >= -255 && s32 <= 255) {
        emit_add_imm32(ctx, src, src, s32);
        fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
        note_bytes(ctx, 2u);
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, src);
        inv_flags(ctx);
        return;
    }

    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, reg_bit(dst) | reg_bit(src), &need_push);
    int32_t adj = (src == T2_SP && need_push) ? (s32 + 4) : s32;
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    if (src == T2_SP && adj >= 0 && adj <= 1020 && (adj & 3) == 0) {
        inv_cache_reg(ctx, t);
        if (adj == 0) {
            fprintf(out, "\tmov %s, sp\n", gp_name(t));
        } else {
            fprintf(out, "\tadd %s, sp, #%d\n", gp_name(t), adj);
        }
        note_bytes(ctx, 2u);
    } else {
        emit_li32_lo(ctx, t, (uint32_t)adj);
        fprintf(out, "\tadd %s, %s\n", gp_name(t), gp_name(src));
        note_bytes(ctx, 2u);
    }
    fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    inv_flags(ctx);
}

static void emit_t1_cmp_imm(T1AsmCtx *ctx, MPReg lhs, uint32_t imm, uint32_t extra_avoid) {
    FILE *out = ctx->base.out;
    if (is_lo(lhs) && imm <= 255u) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
        note_bytes(ctx, 2u);
        inv_flags(ctx);
        return;
    }
    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, reg_bit(lhs) | extra_avoid, &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, imm);
    fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(t));
    note_bytes(ctx, 2u);
    if (need_push) emit_pop_mask(ctx, reg_bit(t)); /* pop preserves APSR flags */
    inv_flags(ctx);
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
    inv_cache_reg(ctx, dst_lo);
    if (ctx->last_z_reg == dst_lo) inv_flags(ctx);
}

/* Emit dst = *(width*)[base + disp] for ANY dst, base in r0..r13 and ANY disp. */
static void emit_load(T1AsmCtx *ctx, MPReg dst, MPReg base, int64_t disp,
                      uint8_t width, bool is_signed) {
    FILE *out = ctx->base.out;
    rewrite_fp_to_sp(ctx, &base, &disp, width);
    base = resolve_hi_alias(ctx, base);
    inv_cache_reg(ctx, dst);

    if (base == T2_SP && is_lo(dst) && width == 4u &&
        disp >= 0 && disp <= 1020 && (disp & 3) == 0) {
        fprintf(out, "\tldr %s, [sp, #%" PRId64 "]\n", gp_name(dst), disp);
        note_bytes(ctx, 2u);
        if (ctx->last_z_reg == dst) inv_flags(ctx);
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

    /* Fast SP-relative 1B/2B load into low dst: add dst, sp, #(disp&~3); ldrb/ldrh dst, [dst, #(disp&3)]. */
    if (base == T2_SP && is_lo(dst) && width < 4u && disp >= 0 && disp <= 1023 &&
        (width != 2u || (disp & 1) == 0)) {
        int64_t aligned = disp & ~3;
        int64_t rem     = disp & 3;
        if (aligned == 0) {
            fprintf(out, "\tmov %s, sp\n", gp_name(dst));
        } else {
            fprintf(out, "\tadd %s, sp, #%" PRId64 "\n", gp_name(dst), aligned);
        }
        note_bytes(ctx, 2u);
        emit_ld_lo(ctx, dst, dst, rem, width, is_signed);
        return;
    }

    if (is_lo(dst)) {
        if (dst != base) {
            emit_add_imm32(ctx, dst, base, disp);
            emit_ld_lo(ctx, dst, dst, 0, width, is_signed);
            return;
        }
        bool need_push = false;
        MPReg t = pick_scratch_lo(ctx, reg_bit(dst), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(t));
        emit_add_imm32(ctx, t, base, (base == T2_SP && need_push) ? (disp + 4) : disp);
        emit_ld_lo(ctx, dst, t, 0, width, is_signed);
        if (need_push) emit_pop_mask(ctx, reg_bit(t));
        if (ctx->last_z_reg == t) inv_flags(ctx);
        return;
    }

    /* High dst (e.g., spill reload into r10/r11/r12). */
    bool need_push = false;
    MPReg t = (is_lo(base) && is_dead_clobberable_lo(ctx, base))
              ? base
              : pick_scratch_lo(ctx, reg_bit(base), &need_push);
    int64_t adj_disp = (base == T2_SP && need_push) ? (disp + 4) : disp;
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    else inv_cache_reg(ctx, t);
    if (base == T2_SP && width == 4u && adj_disp >= 0 && adj_disp <= 1020 && (adj_disp & 3) == 0) {
        fprintf(out, "\tldr %s, [sp, #%" PRId64 "]\n", gp_name(t), adj_disp);
        note_bytes(ctx, 2u);
    } else if (is_lo(base) && adj_disp >= 0 &&
               ((width == 4u && adj_disp <= 124 && (adj_disp & 3) == 0) ||
                (width == 2u && adj_disp <= 62  && (adj_disp & 1) == 0) ||
                (width == 1u && adj_disp <= 31))) {
        emit_ld_lo(ctx, t, base, adj_disp, width, is_signed);
    } else {
        emit_add_imm32(ctx, t, base, adj_disp);
        emit_ld_lo(ctx, t, t, 0, width, is_signed);
    }
    fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(t));
    note_bytes(ctx, 2u);
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    if (ctx->last_z_reg == t) inv_flags(ctx);
}

/* Emit *(width*)[base + disp] = src for ANY src, base in r0..r13 and ANY disp. */
static void emit_store(T1AsmCtx *ctx, MPReg src, MPReg base, int64_t disp, uint8_t width) {
    FILE *out = ctx->base.out;
    const char *mn = (width == 1u) ? "strb" : (width == 2u) ? "strh" : "str";
    rewrite_fp_to_sp(ctx, &base, &disp, width);
    src  = resolve_hi_alias(ctx, src);
    base = resolve_hi_alias(ctx, base);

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

    /* Fast path: high src stored directly to [sp, #disp] (32-bit) needs only ONE low scratch! */
    if (!is_lo(src) && base == T2_SP && width == 4u && disp >= 0 && disp <= 1016 && (disp & 3) == 0) {
        bool need_push = false;
        MPReg sv = pick_scratch_lo(ctx, reg_bit(src), &need_push);
        int64_t adj_disp = need_push ? (disp + 4) : disp;
        if (need_push) emit_push_mask(ctx, reg_bit(sv));
        else inv_cache_reg(ctx, sv);
        fprintf(out, "\tmov %s, %s\n", gp_name(sv), gp_name(src));
        fprintf(out, "\tstr %s, [sp, #%" PRId64 "]\n", gp_name(sv), adj_disp);
        note_bytes(ctx, 4u);
        if (need_push) emit_pop_mask(ctx, reg_bit(sv));
        else set_hi_alias(ctx, src, sv);
        if (ctx->last_z_reg == sv) inv_flags(ctx);
        return;
    }

    /* Fast path: high src stored to [lo_base, #small_disp] needs only ONE low scratch! */
    if (!is_lo(src) && is_lo(base) && disp >= 0 &&
        ((width == 4u && disp <= 124 && (disp & 3) == 0) ||
         (width == 2u && disp <= 62  && (disp & 1) == 0) ||
         (width == 1u && disp <= 31))) {
        bool need_push = false;
        MPReg sv = pick_scratch_lo(ctx, reg_bit(src) | reg_bit(base), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(sv));
        else inv_cache_reg(ctx, sv);
        fprintf(out, "\tmov %s, %s\n", gp_name(sv), gp_name(src));
        if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(base));
        else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(sv), gp_name(base), disp);
        note_bytes(ctx, 4u);
        if (need_push) emit_pop_mask(ctx, reg_bit(sv));
        else set_hi_alias(ctx, src, sv);
        if (ctx->last_z_reg == sv) inv_flags(ctx);
        return;
    }

    uint32_t avoid = reg_bit(src) | reg_bit(base);
    bool push_ea = false, push_sv = false;
    MPReg ea = pick_scratch_lo(ctx, avoid, &push_ea);
    avoid |= reg_bit(ea);
    uint32_t save_mask = push_ea ? reg_bit(ea) : 0u;
    uint32_t n_push = push_ea ? 1u : 0u;
    MPReg sv = src;
    if (!is_lo(src)) {
        sv = pick_scratch_lo(ctx, avoid, &push_sv);
        if (push_sv) {
            save_mask |= reg_bit(sv);
            n_push++;
        }
    }
    if (save_mask != 0u) emit_push_mask(ctx, save_mask);
    else {
        inv_cache_reg(ctx, ea);
        if (!is_lo(src)) inv_cache_reg(ctx, sv);
    }
    if (!is_lo(src)) {
        fprintf(out, "\tmov %s, %s\n", gp_name(sv), gp_name(src));
        note_bytes(ctx, 2u);
    }
    int64_t adj_disp = (base == T2_SP) ? (disp + (int64_t)(n_push * 4u)) : disp;
    if (adj_disp == 0 && is_lo(base)) {
        fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(base));
        note_bytes(ctx, 2u);
    } else if (base == T2_SP && width < 4u && adj_disp >= 0 && adj_disp <= 1023 &&
               (width != 2u || (adj_disp & 1) == 0)) {
        int64_t aligned = adj_disp & ~3;
        int64_t rem     = adj_disp & 3;
        if (aligned == 0) fprintf(out, "\tmov %s, sp\n", gp_name(ea));
        else              fprintf(out, "\tadd %s, sp, #%" PRId64 "\n", gp_name(ea), aligned);
        if (rem == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(ea));
        else          fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(sv), gp_name(ea), rem);
        note_bytes(ctx, 4u);
    } else {
        emit_add_imm32(ctx, ea, base, adj_disp);
        fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(sv), gp_name(ea));
        note_bytes(ctx, 2u);
    }
    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
    inv_flags(ctx);
}

/* Emit a destructive 2-operand low-reg ALU op: d_lo = a_lo OP b_lo. */
static void emit_alu2_lo(T1AsmCtx *ctx, const char *mn, bool commutative,
                         MPReg d, MPReg a, MPReg b) {
    FILE *out = ctx->base.out;
    bool is_mul = (strcmp(mn, "muls") == 0);
    if (d == a) {
        if (is_mul) fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(b), gp_name(d));
        else        fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
        note_bytes(ctx, 2u);
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, !is_mul);
    } else if (d != b) {
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(a));
        if (is_mul) fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(b), gp_name(d));
        else        fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
        note_bytes(ctx, 4u);
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, !is_mul);
    } else if (commutative) {
        if (is_mul) fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(d));
        else        fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(a));
        note_bytes(ctx, 2u);
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, !is_mul);
    } else if (is_dead_clobberable_lo(ctx, a)) {
        inv_cache_reg(ctx, a);
        fprintf(out, "\t%s %s, %s\n", mn, gp_name(a), gp_name(b));
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(a));
        note_bytes(ctx, 4u);
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, !is_mul);
    } else {
        bool need_push = false;
        MPReg t = pick_scratch_lo(ctx, reg_bit(d) | reg_bit(a) | reg_bit(b), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(t));
        else inv_cache_reg(ctx, t);
        fprintf(out, "\tmov %s, %s\n", gp_name(t), gp_name(a));
        fprintf(out, "\t%s %s, %s\n", mn, gp_name(t), gp_name(b));
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(t));
        note_bytes(ctx, 6u);
        inv_cache_reg(ctx, d);
        if (need_push) emit_pop_mask(ctx, reg_bit(t));
        set_z_flag(ctx, d, !is_mul);
    }
}

/* Marshal arbitrary (possibly high) regs into low regs for 3-op ALU (adds/subs or 2-op destructive). */
static void emit_binop_rr(T1AsmCtx *ctx, const char *mn, bool is_3op, bool commutative,
                          MPReg d, MPReg a, MPReg b) {
    FILE *out = ctx->base.out;
    a = resolve_hi_alias(ctx, a);
    b = resolve_hi_alias(ctx, b);

    /* Thumb-1 supports 16-bit high-reg `add rd, rm` when d == a or d == b! */
    if (is_3op && commutative && strcmp(mn, "adds") == 0 && (!is_lo(d) || !is_lo(a) || !is_lo(b))) {
        if (d == a && d != T2_SP && b != T2_SP) {
            fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(b));
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, d);
            inv_flags(ctx);
            return;
        }
        if (d == b && d != T2_SP && a != T2_SP) {
            fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(a));
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, d);
            inv_flags(ctx);
            return;
        }
        if (is_lo(d) && d != a && d != b && a != T2_SP && b != T2_SP) {
            fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(a));
            fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(b));
            note_bytes(ctx, 4u);
            inv_cache_reg(ctx, d);
            inv_flags(ctx);
            return;
        }
    }

    uint32_t avoid = reg_bit(d) | reg_bit(a) | reg_bit(b);
    uint32_t save_mask = 0u;
    MPReg ld = d, la = a, lb = b;
    bool la_is_fresh_scratch = false;

    if (!is_lo(a)) {
        bool np = false;
        if (is_lo(d) && d != b) {
            la = d;
        } else {
            la = pick_scratch_lo(ctx, avoid, &np);
            avoid |= reg_bit(la);
            if (np) save_mask |= reg_bit(la);
            la_is_fresh_scratch = true;
        }
    }
    if (!is_lo(b)) {
        if (b == a) {
            lb = la;
        } else if (is_lo(d) && d != a && d != la) {
            lb = d;
        } else {
            bool np = false;
            lb = pick_scratch_lo(ctx, avoid, &np);
            avoid |= reg_bit(lb);
            if (np) save_mask |= reg_bit(lb);
        }
    }
    if (!is_lo(d)) {
        if (d == a && !is_lo(a)) {
            ld = la;
        } else if (d == b && !is_lo(b)) {
            ld = lb;
        } else if (is_lo(a) && is_dead_clobberable_lo(ctx, a)) {
            ld = la;
        } else if ((is_3op || commutative) && is_lo(b) && is_dead_clobberable_lo(ctx, b)) {
            ld = lb;
        } else {
            bool np = false;
            ld = pick_scratch_lo(ctx, avoid, &np);
            avoid |= reg_bit(ld);
            if (np) save_mask |= reg_bit(ld);
        }
    }

    if (save_mask != 0u) emit_push_mask(ctx, save_mask);
    else {
        if (!is_lo(a)) inv_cache_reg(ctx, la);
        if (!is_lo(b)) inv_cache_reg(ctx, lb);
        inv_cache_reg(ctx, ld);
    }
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
        set_z_flag(ctx, ld, false);
    } else if (!commutative && la_is_fresh_scratch && ld == lb) {
        /* la already holds a mutable scratch copy of high `a` and la != lb: operate in-place on la! */
        fprintf(out, "\t%s %s, %s\n", mn, gp_name(la), gp_name(lb));
        fprintf(out, "\tmov %s, %s\n", gp_name(ld), gp_name(la));
        note_bytes(ctx, 4u);
        inv_flags(ctx);
    } else {
        emit_alu2_lo(ctx, mn, commutative, ld, la, lb);
    }

    inv_cache_reg(ctx, d);
    if (!is_lo(d)) {
        fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
        note_bytes(ctx, 2u);
        if (save_mask == 0u) set_hi_alias(ctx, d, ld);
        inv_flags(ctx);
    }
    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
}

/* Conservative byte distance from current block to target block, including pending/flushed .ltorg pools. */
static uint32_t est_branch_dist(const T1AsmCtx *ctx, uint32_t tb) {
    if (!ctx->blk_off || !ctx->blk_size) return 99999u;
    uint32_t cb = ctx->cur_blk;
    uint32_t ltorg_slack = ctx->lit_count * 4u + 16u;
    if (tb > cb) {
        uint32_t from = ctx->blk_off[cb] + ctx->blk_size[cb];
        return ((ctx->blk_off[tb] > from) ? (ctx->blk_off[tb] - from) : 0u) + ltorg_slack;
    }
    if (ctx->actual_blk_est) {
        return (ctx->cur_emitted_bytes - ctx->actual_blk_est[tb]);
    }
    return ((ctx->blk_off[cb] + ctx->blk_size[cb]) - ctx->blk_off[tb]) + ltorg_slack;
}

static bool t1_can_b8_blk(const T1AsmCtx *ctx, uint32_t tb) {
    uint32_t d = est_branch_dist(ctx, tb);
    return (tb <= ctx->cur_blk && ctx->actual_blk_est) ? (d <= 232u) : (d <= 190u);
}

/* Emit unconditional branch to block label (direct 16-bit b within +-1700B, else far bx r12). */
static void emit_branch_blk(T1AsmCtx *ctx, const MFunc *mf, uint32_t blk_id) {
    inv_cache(ctx);
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t tb = redir_blk(ctx, blk_id);
    if (est_branch_dist(ctx, tb) <= 1700u) {
        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, tb);
        note_bytes(ctx, 2u);
    } else if (pir_arm_has_movw_movt(ctx->base.target)) {
        fprintf(out, "\tb.w %sF%u_B%u\n", lp, mf->fn_index, tb);
        note_bytes(ctx, 4u);
    } else {
        bool np = false;
        MPReg t = pick_scratch_lo(ctx, 0u, &np);
        if (np) emit_push_mask(ctx, reg_bit(t));
        fprintf(out, "\tldr %s, =%sF%u_B%u+1\n", gp_name(t), lp, mf->fn_index, tb);
        note_lit(ctx);
        fprintf(out, "\tmov r12, %s\n", gp_name(t));
        note_bytes(ctx, 2u);
        if (np) emit_pop_mask(ctx, reg_bit(t));
        fprintf(out, "\tbx r12\n");
        note_bytes(ctx, 2u);
    }
    inv_flags(ctx);
}

/* Emit conditional branch to block label: direct 16-bit b<cc> within range, else inverted skip + b. */
static void emit_cond_branch_blk(T1AsmCtx *ctx, const MFunc *mf, MCond cc, uint32_t blk_id) {
    inv_cache(ctx);
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t tb = redir_blk(ctx, blk_id);
    if (t1_can_b8_blk(ctx, tb)) {
        fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index, tb);
        note_bytes(ctx, 2u);
        return;
    }
    MCond inv = pir_asm_invert_cond(cc);
    uint32_t seq = ctx->local_lbl_seq++;
    fprintf(out, "\tb%s %sbrsk_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
    note_bytes(ctx, 2u);
    emit_branch_blk(ctx, mf, blk_id);
    fprintf(out, "%sbrsk_%u:\n", lp, seq);
}

/* Emit comparison for a conditional branch MIR instruction, returning condition in *out_cc.
 * Elides redundant `cmp r, #0` when APSR flags from the previous low-reg ALU op already match! */
static void emit_t1_tst_op(T1AsmCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                           uint32_t avoid_extra, MCond *io_cc) {
    inv_cache(ctx);
    FILE *out = ctx->base.out;
    MCond cc = *io_cc;
    if (rhs_op->kind == MOP_IMM) {
        uint32_t imm = (uint32_t)rhs_op->u.imm;
        if (is_lo(lhs) && imm != 0u && (imm & (imm - 1u)) == 0u &&
            (cc == MCOND_EQ || cc == MCOND_NE)) {
            uint32_t bit = 0u, v = imm;
            while ((v & 1u) == 0u) { v >>= 1u; bit++; }
            uint32_t sh = 31u - bit;
            if (sh == 0u) {
                fprintf(out, "\tcmp %s, #0\n", gp_name(lhs));
                note_bytes(ctx, 2u);
                inv_flags(ctx);
                *io_cc = (cc == MCOND_NE) ? MCOND_MI : MCOND_PL;
                return;
            }
            bool np = false;
            MPReg t = pick_scratch_lo(ctx, reg_bit(lhs) | avoid_extra, &np);
            if (!np || imm > 255u) {
                if (np) emit_push_mask(ctx, reg_bit(t));
                fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(t), gp_name(lhs), sh);
                note_bytes(ctx, 2u);
                if (np) emit_pop_mask(ctx, reg_bit(t));
                inv_flags(ctx);
                *io_cc = (cc == MCOND_NE) ? MCOND_MI : MCOND_PL;
                return;
            }
        }
        uint32_t avoid = reg_bit(lhs) | avoid_extra;
        bool np_ti = false, np_la = false;
        MPReg ti = pick_scratch_lo(ctx, avoid, &np_ti);
        avoid |= reg_bit(ti);
        uint32_t save_mask = np_ti ? reg_bit(ti) : 0u;
        MPReg la = lhs;
        if (!is_lo(lhs)) {
            la = pick_scratch_lo(ctx, avoid, &np_la);
            if (np_la) save_mask |= reg_bit(la);
        }
        if (save_mask != 0u) emit_push_mask(ctx, save_mask);
        if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
        emit_li32_lo(ctx, ti, imm);
        fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(ti));
        note_bytes(ctx, 2u);
        if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
        inv_flags(ctx);
        return;
    }
    MPReg rhs = rhs_op->u.preg;
    if (is_lo(lhs) && is_lo(rhs)) {
        fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(rhs));
        note_bytes(ctx, 2u);
    } else {
        uint32_t avoid = reg_bit(lhs) | reg_bit(rhs) | avoid_extra;
        uint32_t save_mask = 0u;
        MPReg la = lhs, lb = rhs;
        if (!is_lo(lhs)) {
            bool np = false;
            la = pick_scratch_lo(ctx, avoid, &np);
            avoid |= reg_bit(la);
            if (np) save_mask |= reg_bit(la);
        }
        if (!is_lo(rhs)) {
            if (rhs == lhs) {
                lb = la;
            } else {
                bool np = false;
                lb = pick_scratch_lo(ctx, avoid, &np);
                if (np) save_mask |= reg_bit(lb);
            }
        }
        if (save_mask != 0u) emit_push_mask(ctx, save_mask);
        if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
        if (!is_lo(rhs) && rhs != lhs) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(rhs)); note_bytes(ctx, 2u); }
        fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(lb));
        note_bytes(ctx, 2u);
        if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
    }
    inv_flags(ctx);
}

static void emit_cond_cmp(T1AsmCtx *ctx, const MInst *ins, MCond *out_cc) {
    MPReg op0_res = (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG)
                    ? resolve_hi_alias(ctx, ins->ops[0].u.preg) : MREG_NONE;
    MPReg op1_res = (ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG)
                    ? resolve_hi_alias(ctx, ins->ops[1].u.preg) : MREG_NONE;
    inv_cache(ctx);
    FILE *out = ctx->base.out;
    switch ((unsigned)ins->op) {
        case MI_T2_BC: {
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                /* 64-bit unsigned/eq/ne compare: cmp ahi, bhi; bne .Ldone; cmp alo, blo; .Ldone: */
                MPReg alo = ins->ops[0].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                uint32_t avoid_lo = reg_bit(alo) |
                                    ((ins->ops[1].kind == MOP_PREG) ? reg_bit(ins->ops[1].u.preg) : 0u);
                if (ins->ops[5].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, ahi, (uint32_t)ins->ops[5].u.imm, avoid_lo);
                } else {
                    fprintf(out, "\tcmp %s, %s\n", gp_name(ahi), gp_name(ins->ops[5].u.preg));
                    note_bytes(ctx, 2u);
                }
                uint32_t seq = ctx->local_lbl_seq++;
                const char *lp = pir_asm_lbl_pfx(ctx->base.target);
                fprintf(out, "\tbne %sc64_%u\n", lp, seq);
                note_bytes(ctx, 2u);
                if (ins->ops[1].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, alo, (uint32_t)ins->ops[1].u.imm, 0u);
                } else {
                    fprintf(out, "\tcmp %s, %s\n", gp_name(alo), gp_name(ins->ops[1].u.preg));
                    note_bytes(ctx, 2u);
                }
                fprintf(out, "%sc64_%u:\n", lp, seq);
                inv_flags(ctx);
                return;
            }
            if (ins->aux_id == 2u && ins->op_count == 6u) {
                /* 64-bit signed LT/GE compare: cmp alo, blo; mov t1, ahi; sbcs t1, bhi */
                MPReg alo = ins->ops[0].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                bool bhi_is_reg = (ins->ops[5].kind == MOP_PREG);
                MPReg bhi = bhi_is_reg ? ins->ops[5].u.preg : MREG_NONE;
                uint32_t avoid_hi = reg_bit(ahi) | (bhi_is_reg ? reg_bit(bhi) : 0u);
                if (ins->ops[1].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, alo, (uint32_t)ins->ops[1].u.imm, avoid_hi);
                } else {
                    fprintf(out, "\tcmp %s, %s\n", gp_name(alo), gp_name(ins->ops[1].u.preg));
                    note_bytes(ctx, 2u);
                }
                uint32_t avoid = avoid_hi;
                uint32_t save = 0u;
                bool np1 = false;
                MPReg t1 = pick_scratch_lo(ctx, avoid, &np1);
                avoid |= reg_bit(t1);
                if (np1) save |= reg_bit(t1);
                MPReg t2;
                if (bhi_is_reg && is_lo(bhi)) {
                    t2 = bhi;
                } else {
                    bool np2 = false;
                    t2 = pick_scratch_lo(ctx, avoid, &np2);
                    avoid |= reg_bit(t2);
                    if (np2) save |= reg_bit(t2);
                }
                if (save != 0u) emit_push_mask(ctx, save);
                fprintf(out, "\tmov %s, %s\n", gp_name(t1), gp_name(ahi));
                note_bytes(ctx, 2u);
                if (!bhi_is_reg) {
                    fprintf(out, "\tmovs %s, #%u\n", gp_name(t2), (unsigned)(uint32_t)ins->ops[5].u.imm);
                    note_bytes(ctx, 2u);
                } else if (t2 != bhi) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(t2), gp_name(bhi));
                    note_bytes(ctx, 2u);
                }
                fprintf(out, "\tsbcs %s, %s\n", gp_name(t1), gp_name(t2));
                note_bytes(ctx, 2u);
                if (save != 0u) emit_pop_mask(ctx, save);
                inv_flags(ctx);
                return;
            }
            fprintf(out, "\tcmp %s, %s\n", gp_name(op0_res), gp_name(op1_res));
            note_bytes(ctx, 2u);
            inv_flags(ctx);
            return;
        }
        case MI_T2_BCI: {
            MPReg lhs = op0_res;
            uint32_t imm = (uint32_t)ins->ops[1].u.imm;
            MCond cc = ins->ops[2].u.cond;
            if (imm == 0u && lhs == ctx->last_z_reg) {
                if (cc == MCOND_EQ || cc == MCOND_NE) {
                    *out_cc = cc;
                    return;
                }
                if (ctx->last_nz_signed && (cc == MCOND_LT || cc == MCOND_GE)) {
                    *out_cc = (cc == MCOND_LT) ? MCOND_MI : MCOND_PL;
                    return;
                }
            }
            *out_cc = cc;
            emit_t1_cmp_imm(ctx, lhs, imm, 0u);
            return;
        }
        case MI_T2_TST_BR: {
            MPReg lhs = op0_res;
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                /* Single-bit test on a low reg: `lsls tmp, lhs, #(31-bit)` sets N = bit! */
                if (is_lo(lhs) && imm != 0u && (imm & (imm - 1u)) == 0u &&
                    (cc == MCOND_EQ || cc == MCOND_NE)) {
                    uint32_t bit = 0u, v = imm;
                    while ((v & 1u) == 0u) { v >>= 1u; bit++; }
                    bool np = false;
                    MPReg t = pick_scratch_lo(ctx, reg_bit(lhs), &np);
                    if (!np) {
                        uint32_t sh = 31u - bit;
                        if (sh == 0u) {
                            fprintf(out, "\tcmp %s, #0\n", gp_name(lhs));
                        } else {
                            fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(t), gp_name(lhs), sh);
                        }
                        note_bytes(ctx, 2u);
                        inv_flags(ctx);
                        *out_cc = (cc == MCOND_NE) ? MCOND_MI : MCOND_PL;
                        return;
                    }
                }
                uint32_t avoid = reg_bit(lhs);
                bool np_ti = false, np_la = false;
                MPReg ti = pick_scratch_lo(ctx, avoid, &np_ti);
                avoid |= reg_bit(ti);
                uint32_t save_mask = np_ti ? reg_bit(ti) : 0u;
                MPReg la = lhs;
                if (!is_lo(lhs)) {
                    la = pick_scratch_lo(ctx, avoid, &np_la);
                    if (np_la) save_mask |= reg_bit(la);
                }
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
                emit_li32_lo(ctx, ti, imm);
                fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(ti));
                note_bytes(ctx, 2u);
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            } else {
                MPReg rhs = ins->ops[1].u.preg;
                if (is_lo(lhs) && is_lo(rhs)) {
                    fprintf(out, "\ttst %s, %s\n", gp_name(lhs), gp_name(rhs));
                    note_bytes(ctx, 2u);
                } else {
                    uint32_t avoid = reg_bit(lhs) | reg_bit(rhs);
                    uint32_t save_mask = 0u;
                    MPReg la = lhs, lb = rhs;
                    if (!is_lo(lhs)) {
                        bool np = false;
                        la = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(la);
                        if (np) save_mask |= reg_bit(la);
                    }
                    if (!is_lo(rhs)) {
                        if (rhs == lhs) {
                            lb = la;
                        } else {
                            bool np = false;
                            lb = pick_scratch_lo(ctx, avoid, &np);
                            if (np) save_mask |= reg_bit(lb);
                        }
                    }
                    if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                    if (!is_lo(lhs)) { fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(lhs)); note_bytes(ctx, 2u); }
                    if (!is_lo(rhs) && rhs != lhs) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(rhs)); note_bytes(ctx, 2u); }
                    fprintf(out, "\ttst %s, %s\n", gp_name(la), gp_name(lb));
                    note_bytes(ctx, 2u);
                    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                }
            }
            inv_flags(ctx);
            *out_cc = cc;
            return;
        }
        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MPReg r = op0_res;
            *out_cc = (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ;
            if (is_lo(r)) {
                if (r == ctx->last_z_reg) return; /* flags already set! */
                fprintf(out, "\tcmp %s, #0\n", gp_name(r));
                note_bytes(ctx, 2u);
                inv_flags(ctx);
            } else {
                bool np = false;
                MPReg t = pick_scratch_lo(ctx, reg_bit(r), &np);
                if (np) emit_push_mask(ctx, reg_bit(t));
                fprintf(out, "\tmov %s, %s\n\tcmp %s, #0\n", gp_name(t), gp_name(r), gp_name(t));
                note_bytes(ctx, 4u);
                if (np) emit_pop_mask(ctx, reg_bit(t));
                inv_flags(ctx);
            }
            return;
        }
        default:
            *out_cc = MCOND_EQ;
            return;
    }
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
                uint32_t dn = t2_reg_num(d) & 15u, sn = t2_reg_num(s) & 15u;
                if ((is_lo(d) && sn >= 8u && sn < 13u && ctx->hi_alias[sn] == dn) ||
                    (is_lo(s) && dn >= 8u && dn < 13u && ctx->hi_alias[dn] == sn)) {
                    return; /* already mirrored! */
                }
                MPReg eff_s = resolve_hi_alias(ctx, s);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(eff_s));
                note_bytes(ctx, 2u);
                inv_cache_reg(ctx, d);
                if (dn >= 8u && dn < 13u && is_lo(eff_s)) set_hi_alias(ctx, d, eff_s);
                else if (is_lo(d) && sn >= 8u && sn < 13u) set_hi_alias(ctx, s, d);
                if (ctx->last_z_reg == d) inv_flags(ctx);
            }
            return;
        }

        case MI_T2_SYM_ADDR: {
            MPReg dst = ins->ops[0].u.preg;
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (pir_arm_has_movw_movt(target)) {
                inv_cache_reg(ctx, dst);
                const char *d = gp_name(dst);
                int64_t inline_off = (off >= -32768 && off <= 32767) ? off : 0;
                int64_t rem_off    = (off >= -32768 && off <= 32767) ? 0 : off;
                fprintf(out, "\tmovw %s, :lower16:", d);
                pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
                if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
                else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
                fputc('\n', out);
                fprintf(out, "\tmovt %s, :upper16:", d);
                pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
                if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
                else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
                fputc('\n', out);
                note_bytes(ctx, 8u);
                if (rem_off != 0) emit_add_imm32(ctx, dst, dst, rem_off);
                if (ctx->last_z_reg == dst) inv_flags(ctx);
                return;
            }
            if (is_lo(dst) && !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                uint32_t dn = t2_reg_num(dst);
                if (ctx->lo_sym[dn] && strcmp(ctx->lo_sym[dn], sname) == 0 && ctx->lo_sym_off[dn] == off) {
                    return; /* already holds &sname + off! */
                }
                for (uint32_t k = 0u; k < 8u; ++k) {
                    if (ctx->lo_sym[k] && strcmp(ctx->lo_sym[k], sname) == 0 && ctx->lo_sym_off[k] == off) {
                        fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(T2_GP(k)));
                        note_bytes(ctx, 2u);
                        inv_cache_reg(ctx, dst);
                        ctx->lo_sym[dn]     = sname;
                        ctx->lo_sym_off[dn] = off;
                        if (ctx->last_z_reg == dst) inv_flags(ctx);
                        return;
                    }
                }
            }
            bool np = false;
            MPReg lo = is_lo(dst) ? dst : pick_scratch_lo(ctx, reg_bit(dst), &np);
            if (!is_lo(dst) && np) emit_push_mask(ctx, reg_bit(lo));
            else inv_cache_reg(ctx, lo);
            fprintf(out, "\tldr %s, =", gp_name(lo));
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (off > 0) fprintf(out, "+%" PRId64, off);
            else if (off < 0) fprintf(out, "%" PRId64, off);
            fputc('\n', out);
            note_lit(ctx);
            if (!is_lo(dst)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(lo));
                note_bytes(ctx, 2u);
                if (np) {
                    emit_pop_mask(ctx, reg_bit(lo));
                } else {
                    inv_cache_reg(ctx, dst);
                    set_hi_alias(ctx, dst, lo);
                    if (!ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                        ctx->lo_sym[t2_reg_num(lo)]     = sname;
                        ctx->lo_sym_off[t2_reg_num(lo)] = off;
                    }
                }
            } else if (!ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                ctx->lo_sym[t2_reg_num(dst)]     = sname;
                ctx->lo_sym_off[t2_reg_num(dst)] = off;
            }
            if (ctx->last_z_reg == dst || ctx->last_z_reg == lo) inv_flags(ctx);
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
            MPReg d = ins->ops[0].u.preg;
            MPReg b = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg x = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh") : "ldr";
            if (is_lo(d) && is_lo(b) && is_lo(x)) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(d), gp_name(b), gp_name(x));
                note_bytes(ctx, 2u);
                inv_cache_reg(ctx, d);
                if (ctx->last_z_reg == d) inv_flags(ctx);
            } else {
                uint32_t avoid = reg_bit(d) | reg_bit(b) | reg_bit(x);
                uint32_t save_mask = 0u;
                MPReg lb = b, lx = x, ld = d;
                if (!is_lo(b)) {
                    if (is_lo(d) && d != x) {
                        lb = d;
                    } else {
                        bool np = false;
                        lb = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(lb);
                        if (np) save_mask |= reg_bit(lb);
                    }
                }
                if (!is_lo(x)) {
                    if (x == b) {
                        lx = lb;
                    } else if (is_lo(d) && d != b && d != lb) {
                        lx = d;
                    } else {
                        bool np = false;
                        lx = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(lx);
                        if (np) save_mask |= reg_bit(lx);
                    }
                }
                if (!is_lo(d)) {
                    if (is_lo(b) && is_dead_clobberable_lo(ctx, b)) {
                        ld = lb;
                    } else if (is_lo(x) && is_dead_clobberable_lo(ctx, x)) {
                        ld = lx;
                    } else {
                        bool np = false;
                        ld = pick_scratch_lo(ctx, avoid, &np);
                        if (np) save_mask |= reg_bit(ld);
                    }
                }
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                else {
                    if (!is_lo(b)) inv_cache_reg(ctx, lb);
                    if (!is_lo(x)) inv_cache_reg(ctx, lx);
                    inv_cache_reg(ctx, ld);
                }
                if (!is_lo(b)) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b)); note_bytes(ctx, 2u); }
                if (!is_lo(x) && x != b) { fprintf(out, "\tmov %s, %s\n", gp_name(lx), gp_name(x)); note_bytes(ctx, 2u); }
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(ld), gp_name(lb), gp_name(lx));
                note_bytes(ctx, 2u);
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                    note_bytes(ctx, 2u);
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return;
        }

        case MI_T2_ST_IDX: {
            MPReg s = resolve_hi_alias(ctx, ins->ops[0].u.preg);
            MPReg b = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg x = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            const char *mn = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            if (is_lo(s) && is_lo(b) && is_lo(x)) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(s), gp_name(b), gp_name(x));
                note_bytes(ctx, 2u);
            } else {
                uint32_t avoid = reg_bit(s) | reg_bit(b) | reg_bit(x);
                uint32_t save_mask = 0u;
                MPReg ls = s, lb = b, lx = x;
                if (!is_lo(s)) {
                    bool np = false;
                    ls = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(ls);
                    if (np) save_mask |= reg_bit(ls);
                }
                if (!is_lo(b)) {
                    if (b == s) {
                        lb = ls;
                    } else {
                        bool np = false;
                        lb = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(lb);
                        if (np) save_mask |= reg_bit(lb);
                    }
                }
                if (!is_lo(x)) {
                    if (x == s) {
                        lx = ls;
                    } else if (x == b) {
                        lx = lb;
                    } else {
                        bool np = false;
                        lx = pick_scratch_lo(ctx, avoid, &np);
                        if (np) save_mask |= reg_bit(lx);
                    }
                }
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                else {
                    if (!is_lo(s)) inv_cache_reg(ctx, ls);
                    if (!is_lo(b)) inv_cache_reg(ctx, lb);
                    if (!is_lo(x)) inv_cache_reg(ctx, lx);
                }
                if (!is_lo(s)) { fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s)); note_bytes(ctx, 2u); }
                if (!is_lo(b) && b != s) { fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b)); note_bytes(ctx, 2u); }
                if (!is_lo(x) && x != s && x != b) { fprintf(out, "\tmov %s, %s\n", gp_name(lx), gp_name(x)); note_bytes(ctx, 2u); }
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(ls), gp_name(lb), gp_name(lx));
                note_bytes(ctx, 2u);
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return;
        }

        case MI_T2_PUSH: {
            inv_cache(ctx);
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
            inv_flags(ctx);
            return;
        }

        case MI_T2_POP: {
            inv_cache(ctx);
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
                uint32_t r06_mask = mask & 0x7Fu;
                if (r06_mask != 0u) emit_pop_mask(ctx, r06_mask);
                if ((mask & (1u << 7u)) != 0u) {
                    fprintf(out, "\tldr r7, [sp, #4]\n\tmov lr, r7\n\tpop {r7}\n\tadd sp, sp, #4\n");
                    note_bytes(ctx, 8u);
                } else {
                    fprintf(out, "\tpush {r7}\n\tldr r7, [sp, #4]\n\tmov lr, r7\n\tpop {r7}\n\tadd sp, sp, #4\n");
                    note_bytes(ctx, 10u);
                }
            }
            if (pop_pc && !pop_lr) {
                maybe_flush_ltorg(ctx, true);
            }
            inv_flags(ctx);
            return;
        }

        case MI_T2_ADJ_SP:
            emit_adj_sp(ctx, ins->ops[0].u.imm);
            return;

        case MI_T2_ADD:
        case MI_T2_SUB: {
            bool is_add = (ins->op == MI_T2_ADD);
            if (ins->aux_id == 8u && ins->op_count == 4u) {
                inv_cache(ctx);
                inv_flags(ctx);
                MPReg d   = ins->ops[0].u.preg;
                MPReg dov = ins->ops[1].u.preg;
                MPReg a   = ins->ops[2].u.preg;
                bool b_is_reg = (ins->ops[3].kind == MOP_PREG);
                MPReg b   = b_is_reg ? ins->ops[3].u.preg : MREG_NONE;
                uint32_t imm = b_is_reg ? 0u : (uint32_t)ins->ops[3].u.imm;
                uint32_t avoid = reg_bit(d) | reg_bit(dov) | reg_bit(a) | (b_is_reg ? reg_bit(b) : 0u);
                uint32_t save = 0u;
                MPReg ld = d, la = a, lb = b;
                if (!is_lo(d)) {
                    bool np = false;
                    ld = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(ld);
                    if (np) save |= reg_bit(ld);
                }
                if (!is_lo(a)) {
                    bool np = false;
                    la = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(la);
                    if (np) save |= reg_bit(la);
                }
                if (b_is_reg && !is_lo(b)) {
                    if (b == a) {
                        lb = la;
                    } else {
                        bool np = false;
                        lb = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(lb);
                        if (np) save |= reg_bit(lb);
                    }
                }
                if (save != 0u) emit_push_mask(ctx, save);
                if (!is_lo(a)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(a));
                    note_bytes(ctx, 2u);
                }
                if (b_is_reg && !is_lo(b) && b != a) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b));
                    note_bytes(ctx, 2u);
                }
                if (!b_is_reg) {
                    if (imm <= 7u) {
                        fprintf(out, "\t%s %s, %s, #%u\n", is_add ? "adds" : "subs",
                                gp_name(ld), gp_name(la), (unsigned)imm);
                        note_bytes(ctx, 2u);
                    } else {
                        if (ld != la) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(ld), gp_name(la));
                            note_bytes(ctx, 2u);
                        }
                        fprintf(out, "\t%s %s, #%u\n", is_add ? "adds" : "subs",
                                gp_name(ld), (unsigned)imm);
                        note_bytes(ctx, 2u);
                    }
                } else {
                    fprintf(out, "\t%s %s, %s, %s\n", is_add ? "adds" : "subs",
                            gp_name(ld), gp_name(la), gp_name(lb));
                    note_bytes(ctx, 2u);
                }
                if (!is_lo(d)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                    note_bytes(ctx, 2u);
                }
                if (save != 0u) emit_pop_mask(ctx, save);

                bool np_ov = false;
                MPReg ldov = is_lo(dov) ? dov : pick_scratch_lo(ctx, reg_bit(d) | reg_bit(dov), &np_ov);
                if (!is_lo(dov) && np_ov) emit_push_mask(ctx, reg_bit(ldov));
                if (!ins->is_signed) {
                    fprintf(out, "\tsbcs %s, %s\n", gp_name(ldov), gp_name(ldov));
                    if (is_add) {
                        fprintf(out, "\tadds %s, #1\n", gp_name(ldov));
                    } else {
                        fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ldov), gp_name(ldov));
                    }
                    note_bytes(ctx, 4u);
                } else {
                    uint32_t seq = ctx->local_lbl_seq++;
                    fprintf(out, "\tbvs %sovt_%u\n", lp, seq);
                    fprintf(out, "\tmovs %s, #0\n", gp_name(ldov));
                    fprintf(out, "\tb %sove_%u\n", lp, seq);
                    fprintf(out, "%sovt_%u:\n", lp, seq);
                    fprintf(out, "\tmovs %s, #1\n", gp_name(ldov));
                    fprintf(out, "%sove_%u:\n", lp, seq);
                    note_bytes(ctx, 10u);
                }
                if (!is_lo(dov)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(dov), gp_name(ldov));
                    note_bytes(ctx, 2u);
                    if (np_ov) emit_pop_mask(ctx, reg_bit(ldov));
                }
                inv_flags(ctx);
                return;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                inv_cache(ctx);
                /* 64-bit ADDC64 / SUBC64: adds+adcs / subs+sbcs */
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg;
                bool blo_is_reg = (ins->ops[3].kind == MOP_PREG);
                MPReg blo = blo_is_reg ? ins->ops[3].u.preg : MREG_NONE;
                MPReg ahi = ins->ops[4].u.preg;
                bool bhi_is_reg = (ins->ops[5].kind == MOP_PREG);
                MPReg bhi = bhi_is_reg ? ins->ops[5].u.preg : MREG_NONE;

                /* Part 1: low half (sets Carry C; preserves ahi, bhi) */
                uint32_t avoid1 = reg_bit(dlo) | reg_bit(dhi) | reg_bit(alo) | reg_bit(ahi) |
                                  (blo_is_reg ? reg_bit(blo) : 0u) |
                                  (bhi_is_reg ? reg_bit(bhi) : 0u);
                uint32_t save1 = 0u;
                MPReg ldlo = dlo, lalo = alo, lblo = blo;
                if (!is_lo(dlo)) {
                    bool np = false;
                    ldlo = pick_scratch_lo(ctx, avoid1, &np);
                    avoid1 |= reg_bit(ldlo);
                    if (np) save1 |= reg_bit(ldlo);
                }
                if (!is_lo(alo)) {
                    bool np = false;
                    lalo = pick_scratch_lo(ctx, avoid1, &np);
                    avoid1 |= reg_bit(lalo);
                    if (np) save1 |= reg_bit(lalo);
                }
                if (blo_is_reg && !is_lo(blo)) {
                    bool np = false;
                    lblo = pick_scratch_lo(ctx, avoid1, &np);
                    avoid1 |= reg_bit(lblo);
                    if (np) save1 |= reg_bit(lblo);
                }
                if (save1 != 0u) emit_push_mask(ctx, save1);
                if (!is_lo(alo)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(lalo), gp_name(alo));
                    note_bytes(ctx, 2u);
                }
                if (blo_is_reg && !is_lo(blo)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(lblo), gp_name(blo));
                    note_bytes(ctx, 2u);
                }
                if (!blo_is_reg) {
                    fprintf(out, "\t%s %s, %s, #%u\n", is_add ? "adds" : "subs",
                            gp_name(ldlo), gp_name(lalo), (unsigned)(uint32_t)ins->ops[3].u.imm);
                } else {
                    fprintf(out, "\t%s %s, %s, %s\n", is_add ? "adds" : "subs",
                            gp_name(ldlo), gp_name(lalo), gp_name(lblo));
                }
                note_bytes(ctx, 2u);
                if (!is_lo(dlo)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(dlo), gp_name(ldlo));
                    note_bytes(ctx, 2u);
                }
                if (save1 != 0u) emit_pop_mask(ctx, save1);

                /* Part 2: high half (consumes Carry C; only flag-preserving mov/push/pop or movs #0) */
                const char *hmn = is_add ? "adcs" : "sbcs";
                if (bhi_is_reg && is_lo(dhi) && is_lo(ahi) && is_lo(bhi)) {
                    if (dhi == ahi) {
                        fprintf(out, "\t%s %s, %s\n", hmn, gp_name(dhi), gp_name(bhi));
                        note_bytes(ctx, 2u);
                    } else if (is_add && dhi == bhi) {
                        fprintf(out, "\t%s %s, %s\n", hmn, gp_name(dhi), gp_name(ahi));
                        note_bytes(ctx, 2u);
                    } else if (dhi != bhi) {
                        fprintf(out, "\tmov %s, %s\n\t%s %s, %s\n",
                                gp_name(dhi), gp_name(ahi), hmn, gp_name(dhi), gp_name(bhi));
                        note_bytes(ctx, 4u);
                    } else {
                        uint32_t avoid2 = reg_bit(dlo) | reg_bit(dhi) | reg_bit(ahi) | reg_bit(bhi);
                        bool np = false;
                        MPReg lb = pick_scratch_lo(ctx, avoid2, &np);
                        if (np) emit_push_mask(ctx, reg_bit(lb));
                        fprintf(out, "\tmov %s, %s\n\tmov %s, %s\n\t%s %s, %s\n",
                                gp_name(lb), gp_name(bhi), gp_name(dhi), gp_name(ahi),
                                hmn, gp_name(dhi), gp_name(lb));
                        note_bytes(ctx, 6u);
                        if (np) emit_pop_mask(ctx, reg_bit(lb));
                    }
                } else {
                    uint32_t avoid2 = reg_bit(dlo) | reg_bit(dhi) | reg_bit(ahi) |
                                      (bhi_is_reg ? reg_bit(bhi) : 0u);
                    uint32_t save2 = 0u;
                    MPReg ldhi = dhi;
                    if (!is_lo(dhi)) {
                        bool np = false;
                        ldhi = pick_scratch_lo(ctx, avoid2, &np);
                        avoid2 |= reg_bit(ldhi);
                        if (np) save2 |= reg_bit(ldhi);
                    }
                    MPReg lbhi;
                    if (bhi_is_reg && is_lo(bhi) && bhi != ldhi) {
                        lbhi = bhi;
                    } else {
                        bool np = false;
                        lbhi = pick_scratch_lo(ctx, avoid2, &np);
                        avoid2 |= reg_bit(lbhi);
                        if (np) save2 |= reg_bit(lbhi);
                    }
                    if (save2 != 0u) emit_push_mask(ctx, save2);
                    if (!bhi_is_reg) {
                        fprintf(out, "\tmovs %s, #%u\n", gp_name(lbhi),
                                (unsigned)(uint32_t)ins->ops[5].u.imm);
                        note_bytes(ctx, 2u);
                    } else if (lbhi != bhi) {
                        fprintf(out, "\tmov %s, %s\n", gp_name(lbhi), gp_name(bhi));
                        note_bytes(ctx, 2u);
                    }
                    if (ldhi != ahi) {
                        fprintf(out, "\tmov %s, %s\n", gp_name(ldhi), gp_name(ahi));
                        note_bytes(ctx, 2u);
                    }
                    fprintf(out, "\t%s %s, %s\n", hmn, gp_name(ldhi), gp_name(lbhi));
                    note_bytes(ctx, 2u);
                    if (!is_lo(dhi)) {
                        fprintf(out, "\tmov %s, %s\n", gp_name(dhi), gp_name(ldhi));
                        note_bytes(ctx, 2u);
                    }
                    if (save2 != 0u) emit_pop_mask(ctx, save2);
                }
                inv_flags(ctx);
                return;
            }
            emit_binop_rr(ctx, is_add ? "adds" : "subs", true, is_add,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;
        }

        case MI_T2_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            if (is_lo(d) && is_lo(s)) {
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(d), gp_name(s));
                note_bytes(ctx, 2u);
                inv_cache_reg(ctx, d);
                set_z_flag(ctx, d, false);
            } else {
                uint32_t avoid = reg_bit(d) | reg_bit(s);
                uint32_t save_mask = 0u;
                MPReg ls = s, ld = d;
                if (!is_lo(s)) {
                    if (is_lo(d)) {
                        ls = d;
                    } else {
                        bool np = false;
                        ls = pick_scratch_lo(ctx, avoid, &np);
                        avoid |= reg_bit(ls);
                        if (np) save_mask |= reg_bit(ls);
                    }
                }
                if (!is_lo(d)) {
                    if (d == s && !is_lo(s)) {
                        ld = ls;
                    } else if (is_lo(s) && is_dead_clobberable_lo(ctx, s)) {
                        ld = ls;
                    } else {
                        bool np = false;
                        ld = pick_scratch_lo(ctx, avoid, &np);
                        if (np) save_mask |= reg_bit(ld);
                    }
                }
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                else {
                    if (!is_lo(s)) inv_cache_reg(ctx, ls);
                    inv_cache_reg(ctx, ld);
                }
                if (!is_lo(s)) { fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s)); note_bytes(ctx, 2u); }
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ld), gp_name(ls));
                note_bytes(ctx, 2u);
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                    note_bytes(ctx, 2u);
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return;
        }

        case MI_T2_MUL:
            emit_binop_rr(ctx, "muls", false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_DIV: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            fprintf(out, "\t%s %s, %s, %s\n",
                    ins->is_signed ? "sdiv" : "udiv",
                    gp_name(d), gp_name(a), gp_name(b));
            note_bytes(ctx, 4u);
            inv_cache_reg(ctx, d);
            if (ctx->last_z_reg == d) inv_flags(ctx);
            return;
        }

        case MI_T2_AND:
            if (ins->aux_lane2 == 1u) {
                emit_binop_rr(ctx, "bics", false, false,
                              ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            } else {
                emit_binop_rr(ctx, "ands", false, true,
                              ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            }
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
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (is_lo(d) && is_lo(s)) {
                if (ins->op == MI_T2_ANDI && imm == 0xFFu) {
                    fprintf(out, "\tuxtb %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                    return;
                }
                if (ins->op == MI_T2_ANDI && imm == 0xFFFFu) {
                    fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                    return;
                }
                if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                    fprintf(out, "\tmvns %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    set_z_flag(ctx, d, true);
                    return;
                }
                /* AND with contiguous low bitmask (1<<k)-1 when d is low: lsls + lsrs (2 insns, no scratch!) */
                if (ins->op == MI_T2_ANDI && imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u, v = imm;
                    while (v != 0u) { w++; v >>= 1u; }
                    uint32_t sh = 32u - w;
                    fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(d), gp_name(s), sh);
                    fprintf(out, "\tlsrs %s, %s, #%u\n", gp_name(d), gp_name(d), sh);
                    note_bytes(ctx, 4u);
                    inv_cache_reg(ctx, d);
                    set_z_flag(ctx, d, true);
                    return;
                }
            }
            const char *mn = (ins->op == MI_T2_ANDI) ? "ands"
                           : (ins->op == MI_T2_ORI)  ? "orrs" : "eors";
            /* When d != s and both are low, materialize imm into d directly and do `op d, s` (no scratch!). */
            if (is_lo(d) && is_lo(s) && d != s) {
                emit_li32_lo(ctx, d, imm);
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(s));
                note_bytes(ctx, 2u);
                set_z_flag(ctx, d, true);
                return;
            }
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            bool np_ti = false;
            MPReg ti = pick_scratch_lo(ctx, avoid, &np_ti);
            avoid |= reg_bit(ti);
            uint32_t save_mask = np_ti ? reg_bit(ti) : 0u;
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                bool np = false;
                ls = pick_scratch_lo(ctx, avoid, &np);
                avoid |= reg_bit(ls);
                if (np) save_mask |= reg_bit(ls);
            }
            if (!is_lo(d)) {
                ld = ti;
            }
            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            else {
                if (!is_lo(s)) inv_cache_reg(ctx, ls);
                inv_cache_reg(ctx, ld);
            }
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            emit_li32_lo(ctx, ti, imm);
            emit_alu2_lo(ctx, mn, true, ld, ls, ti);
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                inv_flags(ctx);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return;
        }

        case MI_T2_SHL:
            emit_binop_rr(ctx, "lsls", false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return;

        case MI_T2_LSR:
            emit_binop_rr(ctx, ins->aux_id == 1u ? "rors" : "lsrs", false, false,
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
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            if (sh == 0u) {
                if (d != s) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return;
            }
            if (ins->op == MI_T2_LSRI && ins->aux_id == 1u) {
                /* Thumb-1 immediate rotate right: movs tc, #sh; rors ld, tc */
                uint32_t avoid = reg_bit(d) | reg_bit(s);
                uint32_t save_mask = 0u;
                MPReg ld = d;
                if (!is_lo(d)) {
                    bool np = false;
                    ld = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(ld);
                    if (np) save_mask |= reg_bit(ld);
                }
                bool np_tc = false;
                MPReg tc = pick_scratch_lo(ctx, avoid, &np_tc);
                if (np_tc) save_mask |= reg_bit(tc);
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                else {
                    inv_cache_reg(ctx, ld);
                    inv_cache_reg(ctx, tc);
                }
                if (ld != s) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(ld), gp_name(s));
                    note_bytes(ctx, 2u);
                }
                fprintf(out, "\tmovs %s, #%u\n\trors %s, %s\n",
                        gp_name(tc), sh, gp_name(ld), gp_name(tc));
                note_bytes(ctx, 4u);
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                    note_bytes(ctx, 2u);
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                    inv_flags(ctx);
                } else {
                    set_z_flag(ctx, ld, true);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                return;
            }
            const char *mn = (ins->op == MI_T2_SHLI) ? "lsls"
                           : (ins->op == MI_T2_LSRI) ? "lsrs" : "asrs";
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            uint32_t save_mask = 0u;
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                if (is_lo(d)) {
                    ls = d;
                } else {
                    bool np = false;
                    ls = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(ls);
                    if (np) save_mask |= reg_bit(ls);
                }
            }
            if (!is_lo(d)) {
                if (d == s && !is_lo(s)) {
                    ld = ls;
                } else if (is_lo(s) && is_dead_clobberable_lo(ctx, s)) {
                    ld = ls;
                } else {
                    bool np = false;
                    ld = pick_scratch_lo(ctx, avoid, &np);
                    if (np) save_mask |= reg_bit(ld);
                }
            }
            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            else {
                if (!is_lo(s)) inv_cache_reg(ctx, ls);
                inv_cache_reg(ctx, ld);
            }
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(ld), gp_name(ls), sh);
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                inv_flags(ctx);
            } else {
                set_z_flag(ctx, ld, true);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return;
        }

        case MI_T2_EXT: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "sxtb" : "uxtb")
                                                : (ins->is_signed ? "sxth" : "uxth");
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            uint32_t avoid = reg_bit(d) | reg_bit(s);
            uint32_t save_mask = 0u;
            MPReg ld = d, ls = s;
            if (!is_lo(s)) {
                if (is_lo(d)) {
                    ls = d;
                } else {
                    bool np = false;
                    ls = pick_scratch_lo(ctx, avoid, &np);
                    avoid |= reg_bit(ls);
                    if (np) save_mask |= reg_bit(ls);
                }
            }
            if (!is_lo(d)) {
                if (d == s && !is_lo(s)) {
                    ld = ls;
                } else if (is_lo(s) && is_dead_clobberable_lo(ctx, s)) {
                    ld = ls;
                } else {
                    bool np = false;
                    ld = pick_scratch_lo(ctx, avoid, &np);
                    if (np) save_mask |= reg_bit(ld);
                }
            }
            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            else {
                if (!is_lo(s)) inv_cache_reg(ctx, ls);
                inv_cache_reg(ctx, ld);
            }
            if (!is_lo(s)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(ls), gp_name(s));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(ld), gp_name(ls));
            note_bytes(ctx, 2u);
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            if (ctx->last_z_reg == d || ctx->last_z_reg == ld) inv_flags(ctx);
            return;
        }

        case MI_T2_CMP_SET: {
            inv_cache(ctx);
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            MCond cc = ins->ops[3].u.cond;
            bool np = false;
            MPReg ld = is_lo(d) ? d : pick_scratch_lo(ctx, reg_bit(a) | reg_bit(b), &np);
            if (!is_lo(d) && np) {
                if (is_lo(a) && is_dead_clobberable_lo(ctx, a)) {
                    ld = a;
                    np = false;
                } else if (is_lo(b) && is_dead_clobberable_lo(ctx, b)) {
                    ld = b;
                    np = false;
                }
            }
            if (!is_lo(d) && np) emit_push_mask(ctx, reg_bit(ld));
            bool flags_match_ld = true;
            if (cc == MCOND_CC || cc == MCOND_CS || cc == MCOND_HI || cc == MCOND_LS) {
                /* Branchless carry idioms (3 cycles, 0 branches):
                 * CC (a <u b): cmp a,b; sbcs ld,ld; rsbs ld,ld,#0
                 * CS (a >=u b): cmp a,b; sbcs ld,ld; adds ld,#1
                 * HI (a >u b): cmp b,a; sbcs ld,ld; rsbs ld,ld,#0
                 * LS (a <=u b): cmp b,a; sbcs ld,ld; adds ld,#1 */
                bool swap_ab = (cc == MCOND_HI || cc == MCOND_LS);
                bool want_borrow = (cc == MCOND_CC || cc == MCOND_HI);
                fprintf(out, "\tcmp %s, %s\n", gp_name(swap_ab ? b : a), gp_name(swap_ab ? a : b));
                fprintf(out, "\tsbcs %s, %s\n", gp_name(ld), gp_name(ld));
                if (want_borrow) {
                    fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ld), gp_name(ld));
                } else {
                    fprintf(out, "\tadds %s, #1\n", gp_name(ld));
                }
                note_bytes(ctx, 6u);
            } else if (ld != a && ld != b) {
                /* 1-branch compact form (4 insns, 8B, 4-5 cycles); Z holds cmp a,b on taken path! */
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
                fprintf(out, "\tcmp %s, %s\n", gp_name(a), gp_name(b));
                fprintf(out, "\tb%s %scse_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
                fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
                fprintf(out, "%scse_%u:\n", lp, seq);
                note_bytes(ctx, 8u);
                flags_match_ld = false;
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tcmp %s, %s\n", gp_name(a), gp_name(b));
                fprintf(out, "\tb%s %scst_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
                fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
                fprintf(out, "\tb %scse_%u\n", lp, seq);
                fprintf(out, "%scst_%u:\n", lp, seq);
                fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
                fprintf(out, "%scse_%u:\n", lp, seq);
                note_bytes(ctx, 12u);
            }
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                if (np) emit_pop_mask(ctx, reg_bit(ld));
                inv_flags(ctx);
            } else if (flags_match_ld) {
                set_z_flag(ctx, ld, true);
            } else {
                inv_flags(ctx);
            }
            return;
        }

        case MI_T2_CMPI_SET: {
            inv_cache(ctx);
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            MCond cc = ins->ops[3].u.cond;
            bool np = false;
            MPReg ld = is_lo(d) ? d : pick_scratch_lo(ctx, reg_bit(a), &np);
            if (!is_lo(d) && np && is_lo(a) && is_dead_clobberable_lo(ctx, a)) {
                ld = a;
                np = false;
            }
            if (!is_lo(d) && np) emit_push_mask(ctx, reg_bit(ld));
            bool flags_match_ld = true;
            if (imm == 0u && is_lo(a) && (cc == MCOND_EQ || cc == MCOND_NE)) {
                /* Branchless zero test (2-3 cycles, 0 branches):
                 * EQ (a == 0): rsbs ld,a,#0; adcs ld,a (if ld!=a) else subs ld,a,#1; sbcs ld,ld; rsbs ld,ld,#0
                 * NE (a != 0): subs ld,a,#1; sbcs ld,ld; adds ld,#1 */
                if (cc == MCOND_EQ && ld != a) {
                    fprintf(out, "\trsbs %s, %s, #0\n\tadcs %s, %s\n",
                            gp_name(ld), gp_name(a), gp_name(ld), gp_name(a));
                    note_bytes(ctx, 4u);
                } else {
                    fprintf(out, "\tsubs %s, %s, #1\n\tsbcs %s, %s\n",
                            gp_name(ld), gp_name(a), gp_name(ld), gp_name(ld));
                    if (cc == MCOND_EQ) {
                        fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ld), gp_name(ld));
                    } else {
                        fprintf(out, "\tadds %s, #1\n", gp_name(ld));
                    }
                    note_bytes(ctx, 6u);
                }
            } else if (cc == MCOND_CC || cc == MCOND_CS) {
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                fprintf(out, "\tsbcs %s, %s\n", gp_name(ld), gp_name(ld));
                if (cc == MCOND_CC) {
                    fprintf(out, "\trsbs %s, %s, #0\n", gp_name(ld), gp_name(ld));
                } else {
                    fprintf(out, "\tadds %s, #1\n", gp_name(ld));
                }
                note_bytes(ctx, 4u);
            } else if (ld != a) {
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
                note_bytes(ctx, 2u);
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                fprintf(out, "\tb%s %scse_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
                fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
                fprintf(out, "%scse_%u:\n", lp, seq);
                note_bytes(ctx, 4u);
                flags_match_ld = false;
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                fprintf(out, "\tb%s %scst_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
                fprintf(out, "\tmovs %s, #0\n", gp_name(ld));
                fprintf(out, "\tb %scse_%u\n", lp, seq);
                fprintf(out, "%scst_%u:\n", lp, seq);
                fprintf(out, "\tmovs %s, #1\n", gp_name(ld));
                fprintf(out, "%scse_%u:\n", lp, seq);
                note_bytes(ctx, 10u);
            }
            if (!is_lo(d)) {
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                note_bytes(ctx, 2u);
                if (np) emit_pop_mask(ctx, reg_bit(ld));
                inv_flags(ctx);
            } else if (flags_match_ld) {
                set_z_flag(ctx, ld, true);
            } else {
                inv_flags(ctx);
            }
            return;
        }

        case MI_T2_CMP_SELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg a  = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg tv = resolve_hi_alias(ctx, ins->ops[3].u.preg);
            MPReg fv = resolve_hi_alias(ctx, ins->ops[4].u.preg);
            MOperand rhs_op = ins->ops[2];
            if (rhs_op.kind == MOP_PREG) {
                rhs_op.u.preg = resolve_hi_alias(ctx, rhs_op.u.preg);
            }
            MCond cc = (MCond)ins->aux_id;
            if (tv == fv) {
                if (d != tv) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return;
            }
            inv_cache(ctx);
            bool d_free_cmp = is_clobberable_lo(ctx, d) && d != a && d != tv && d != fv &&
                              (rhs_op.kind != MOP_PREG || d != rhs_op.u.preg);
            uint32_t saved_live = ctx->cur_live_after;
            uint32_t extra_av = reg_bit(tv) | reg_bit(fv) | (d_free_cmp ? 0u : reg_bit(d));
            if (d_free_cmp) ctx->cur_live_after &= ~reg_bit(d);
            uint32_t seq = ctx->local_lbl_seq++;
            if (ins->aux_id2 == 1u) {
                emit_t1_tst_op(ctx, a, &rhs_op, extra_av, &cc);
            } else if (rhs_op.kind == MOP_IMM) {
                uint32_t imm = (uint32_t)rhs_op.u.imm;
                bool z_elide = false;
                if (imm == 0u && a == ctx->last_z_reg) {
                    if (cc == MCOND_EQ || cc == MCOND_NE) {
                        z_elide = true;
                    } else if (ctx->last_nz_signed && (cc == MCOND_LT || cc == MCOND_GE)) {
                        cc = (cc == MCOND_LT) ? MCOND_MI : MCOND_PL;
                        z_elide = true;
                    }
                }
                if (!z_elide) {
                    emit_t1_cmp_imm(ctx, a, imm, extra_av);
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n", gp_name(a), gp_name(rhs_op.u.preg));
                note_bytes(ctx, 2u);
                inv_flags(ctx);
            }
            ctx->cur_live_after = saved_live;
            MCond inv = pir_asm_invert_cond(cc);
            if (d == fv) {
                fprintf(out, "\tb%s %ssele_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 4u);
            } else if (d == tv) {
                fprintf(out, "\tb%s %ssele_%u\n", pir_asm_arm32_cond_str(cc), lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 4u);
            } else {
                /* mov d, fv (0x4600) preserves APSR flags; d != tv && d != fv */
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
                fprintf(out, "\tb%s %ssele_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 6u);
            }
            inv_flags(ctx);
            return;
        }

        case MI_T2_SELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg c  = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg tv = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            MPReg fv = resolve_hi_alias(ctx, ins->ops[3].u.preg);
            if (tv == fv) {
                if (d != tv) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return;
            }
            inv_cache(ctx);
            uint32_t seq = ctx->local_lbl_seq++;
            if (is_lo(c)) {
                if (c != ctx->last_z_reg) {
                    fprintf(out, "\tcmp %s, #0\n", gp_name(c));
                    note_bytes(ctx, 2u);
                }
            } else {
                bool np = false;
                MPReg t;
                if (is_clobberable_lo(ctx, d) && d != tv && d != fv) {
                    t = d;
                } else {
                    t = pick_scratch_lo(ctx, reg_bit(d) | reg_bit(tv) | reg_bit(fv), &np);
                }
                if (np) emit_push_mask(ctx, reg_bit(t));
                fprintf(out, "\tmov %s, %s\n\tcmp %s, #0\n", gp_name(t), gp_name(c), gp_name(t));
                note_bytes(ctx, 4u);
                if (np) emit_pop_mask(ctx, reg_bit(t));
            }
            if (d == fv) {
                fprintf(out, "\tbeq %ssele_%u\n", lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 4u);
            } else if (d == tv) {
                fprintf(out, "\tbne %ssele_%u\n", lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 4u);
            } else {
                /* mov d, fv (0x4600) preserves APSR flags; d != tv && d != fv */
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(fv));
                fprintf(out, "\tbeq %ssele_%u\n", lp, seq);
                fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(tv));
                fprintf(out, "%ssele_%u:\n", lp, seq);
                note_bytes(ctx, 6u);
            }
            inv_flags(ctx);
            return;
        }

        case MI_T2_DMB:
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_LD:
            if (pir_arm_has_lda_stl(target)) {
                const char *mn = (ins->width == 1u) ? "ldab" : (ins->width == 2u) ? "ldah" : "lda";
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                note_bytes(ctx, 4u);
                inv_cache_reg(ctx, ins->ops[0].u.preg);
                if (ctx->last_z_reg == ins->ops[0].u.preg) inv_flags(ctx);
                return;
            }
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width, false);
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_ST:
            if (pir_arm_has_lda_stl(target)) {
                const char *mn = (ins->width == 1u) ? "stlb" : (ins->width == 2u) ? "stlh" : "stl";
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                note_bytes(ctx, 4u);
                return;
            }
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width);
            fprintf(out, "\tdmb sy\n");
            note_bytes(ctx, 4u);
            return;

        case MI_T2_ATOMIC_RMW: {
            inv_cache(ctx);
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            uint32_t avoid = reg_bit(d) | reg_bit(p) | reg_bit(v);
            bool np0 = false, np1 = false;
            MPReg t_pm = pick_scratch_lo(ctx, avoid, &np0); avoid |= reg_bit(t_pm);
            MPReg t_nv = pick_scratch_lo(ctx, avoid, &np1);
            uint32_t sm = (np0 ? reg_bit(t_pm) : 0u) | (np1 ? reg_bit(t_nv) : 0u);
            const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            const char *stm = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            if (sm != 0u) emit_push_mask(ctx, sm);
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
            if (sm != 0u) emit_pop_mask(ctx, sm);
            inv_flags(ctx);
            return;
        }

        case MI_T2_ATOMIC_CAS: {
            inv_cache(ctx);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t avoid = reg_bit(d_old) | reg_bit(d_ok) | reg_bit(p) | reg_bit(exp) | reg_bit(des);
            bool np = false;
            MPReg t_pm = pick_scratch_lo(ctx, avoid, &np);
            const char *ldm = (ins->width == 1u) ? "ldrb" : (ins->width == 2u) ? "ldrh" : "ldr";
            const char *stm = (ins->width == 1u) ? "strb" : (ins->width == 2u) ? "strh" : "str";
            uint32_t seq = ctx->local_lbl_seq++;
            if (np) emit_push_mask(ctx, reg_bit(t_pm));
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
            if (np) emit_pop_mask(ctx, reg_bit(t_pm));
            inv_flags(ctx);
            return;
        }

        case MI_T2_B:
            emit_branch_blk(ctx, mf, ins->ops[0].u.block_id);
            maybe_flush_ltorg(ctx, true);
            return;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            emit_cond_cmp(ctx, ins, &cc);
            emit_cond_branch_blk(ctx, mf, cc, ins->ops[3].u.block_id);
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MPReg r = resolve_hi_alias(ctx, ins->ops[0].u.preg);
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            if (pir_arm_has_movw_movt(target) && is_lo(r) &&
                tb > ctx->cur_blk && est_branch_dist(ctx, tb) <= 100u) {
                fprintf(out, "\t%s %s, %sF%u_B%u\n",
                        (ins->op == MI_T2_BR_NZ) ? "cbnz" : "cbz",
                        gp_name(r), lp, mf->fn_index, tb);
                note_bytes(ctx, 2u);
                return;
            }
            MCond cc = MCOND_EQ;
            emit_cond_cmp(ctx, ins, &cc);
            emit_cond_branch_blk(ctx, mf, cc, ins->ops[1].u.block_id);
            return;
        }

        case MI_T2_CALL:
            inv_cache(ctx);
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
            fputc('\n', out);
            note_bytes(ctx, 4u);
            inv_flags(ctx);
            return;

        case MI_T2_CALL_IND:
            inv_cache(ctx);
            fprintf(out, "\tblx %s\n", gp_name(ins->ops[0].u.preg));
            note_bytes(ctx, 2u);
            inv_flags(ctx);
            return;

        case MI_T2_SWITCH_TBL: {
            inv_cache(ctx);
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t seq = ctx->local_lbl_seq++;
            bool np0 = false, np1 = false;
            MPReg t0 = is_dead_clobberable_lo(ctx, idx)
                       ? idx
                       : pick_scratch_lo(ctx, reg_bit(idx), &np0);
            MPReg t1 = pick_scratch_lo(ctx, reg_bit(idx) | reg_bit(t0), &np1);
            uint32_t save_mask = (np0 ? reg_bit(t0) : 0u) | (np1 ? reg_bit(t1) : 0u);

            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            if (t0 != idx) {
                fprintf(out, "\tmov %s, %s\n", gp_name(t0), gp_name(idx));
                note_bytes(ctx, 2u);
            }
            if (jt->num_entries <= 255u) {
                fprintf(out, "\tcmp %s, #%u\n", gp_name(t0), jt->num_entries);
                note_bytes(ctx, 2u);
            } else {
                emit_li32_lo(ctx, t1, jt->num_entries);
                fprintf(out, "\tcmp %s, %s\n", gp_name(t0), gp_name(t1));
                note_bytes(ctx, 2u);
            }
            fprintf(out, "\tblo %sswin_%u\n", lp, seq);
            note_bytes(ctx, 2u);
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            emit_branch_blk(ctx, mf, jt->default_blk);
            fprintf(out, "%sswin_%u:\n", lp, seq);
            fprintf(out, "\tldr %s, =%sF%u_JT%u\n", gp_name(t1), lp, mf->fn_index, jtid);
            note_lit(ctx);
            fprintf(out, "\tlsls %s, %s, #2\n", gp_name(t0), gp_name(t0));
            fprintf(out, "\tldr %s, [%s, %s]\n", gp_name(t0), gp_name(t1), gp_name(t0));
            fprintf(out, "\tmov r12, %s\n", gp_name(t0));
            note_bytes(ctx, 6u);
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            fprintf(out, "\tbx r12\n");
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "\t.ltorg\n");
            ctx->cur_emitted_bytes += 4u + ctx->lit_count * 4u + jt->num_entries * 4u;
            ctx->lit_count          = 0u;
            ctx->lit_est_bytes      = 0u;
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u + 1\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            inv_flags(ctx);
            return;
        }

        case MI_T2_RET:
            inv_cache(ctx);
            fprintf(out, "\tbx lr\n");
            note_bytes(ctx, 2u);
            maybe_flush_ltorg(ctx, true);
            inv_flags(ctx);
            return;

        case MI_T2_TRAP:
            inv_cache(ctx);
            fprintf(out, "\tbl __pir_t2_trap\n");
            note_bytes(ctx, 4u);
            maybe_flush_ltorg(ctx, true);
            inv_flags(ctx);
            return;

        default:
            pir_asm_unexpected_op("thumb1", ins->op);
    }
}

/* =========================================================================
 * Backward GP Liveness, Forward Value-Range Dataflow & Peephole Helpers
 * ========================================================================= */

static void t1_step_val_range(const MInst *ins, uint16_t *u8, uint16_t *u16, uint16_t *nz) {
    if (ins->op == MI_NOP) return;
    if (ins->is_call || ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) {
        const uint16_t clob = 0x500Fu; /* r0..r3, r12, lr */
        *u8  &= (uint16_t)~clob;
        *u16 &= (uint16_t)~clob;
        *nz  &= (uint16_t)~clob;
        return;
    }
    if (ins->op == MI_T2_POP) {
        uint16_t pm = (uint16_t)(ins->aux_id & 0xFFFFu);
        *u8  &= (uint16_t)~pm;
        *u16 &= (uint16_t)~pm;
        *nz  &= (uint16_t)~pm;
        return;
    }
    bool new_u8 = false, new_u16 = false, new_nz = false;
    MPReg d = MREG_NONE;
    if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
        ins->ops[0].u.preg < 16u) {
        d = ins->ops[0].u.preg;
        if (ins->op == MI_T2_LD || ins->op == MI_T2_LD_IDX) {
            if (!ins->is_signed && ins->width == 1u) { new_u8 = true; new_u16 = true; }
            else if (!ins->is_signed && ins->width == 2u) { new_u16 = true; }
        } else if (ins->op == MI_T2_EXT) {
            if (!ins->is_signed && ins->width == 1u) { new_u8 = true; new_u16 = true; }
            else if (!ins->is_signed && ins->width == 2u) { new_u16 = true; }
        } else if (ins->op == MI_T2_LI && ins->op_count >= 2u && ins->ops[1].kind == MOP_IMM) {
            uint32_t imm = (uint32_t)ins->ops[1].u.imm;
            if (imm <= 0xFFu)   { new_u8 = true; new_u16 = true; }
            else if (imm <= 0xFFFFu) { new_u16 = true; }
            if (imm != 0u)      { new_nz = true; }
        } else if (ins->op == MI_T2_ANDI && ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (imm <= 0xFFu)   { new_u8 = true; new_u16 = true; }
            else if (imm <= 0xFFFFu) { new_u16 = true; }
        } else if (ins->op == MI_T2_AND && ins->aux_lane2 == 0u && ins->op_count >= 3u &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG) {
            uint16_t b1 = (uint16_t)reg_bit(ins->ops[1].u.preg);
            uint16_t b2 = (uint16_t)reg_bit(ins->ops[2].u.preg);
            if (((*u8 & b1) != 0u) || ((*u8 & b2) != 0u))   { new_u8 = true; new_u16 = true; }
            else if (((*u16 & b1) != 0u) || ((*u16 & b2) != 0u)) { new_u16 = true; }
        } else if ((ins->op == MI_T2_OR || ins->op == MI_T2_XOR) && ins->op_count >= 3u &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG) {
            uint16_t b1 = (uint16_t)reg_bit(ins->ops[1].u.preg);
            uint16_t b2 = (uint16_t)reg_bit(ins->ops[2].u.preg);
            if (((*u8 & b1) != 0u) && ((*u8 & b2) != 0u))   { new_u8 = true; new_u16 = true; }
            else if (((*u16 & b1) != 0u) && ((*u16 & b2) != 0u)) { new_u16 = true; }
        } else if (ins->op == MI_T2_LSRI && ins->aux_id == 0u && ins->op_count >= 3u &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_IMM) {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            uint16_t b1 = (uint16_t)reg_bit(ins->ops[1].u.preg);
            if (sh >= 24u || (*u8 & b1) != 0u)  { new_u8 = true; new_u16 = true; }
            else if (sh >= 16u || (*u16 & b1) != 0u) { new_u16 = true; }
        } else if (ins->op == MI_T2_MOV && ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
            uint16_t bs = (uint16_t)reg_bit(ins->ops[1].u.preg);
            new_u8  = ((*u8  & bs) != 0u);
            new_u16 = ((*u16 & bs) != 0u);
            new_nz  = ((*nz  & bs) != 0u);
        } else if (ins->op == MI_T2_SELECT && ins->op_count >= 4u &&
                   ins->ops[2].kind == MOP_PREG && ins->ops[3].kind == MOP_PREG) {
            uint16_t bt = (uint16_t)reg_bit(ins->ops[2].u.preg);
            uint16_t bf = (uint16_t)reg_bit(ins->ops[3].u.preg);
            new_u8  = (((*u8  & bt) != 0u) && ((*u8  & bf) != 0u));
            new_u16 = (((*u16 & bt) != 0u) && ((*u16 & bf) != 0u));
            new_nz  = (((*nz  & bt) != 0u) && ((*nz  & bf) != 0u));
        } else if (ins->op == MI_T2_CMP_SELECT && ins->op_count >= 5u &&
                   ins->ops[3].kind == MOP_PREG && ins->ops[4].kind == MOP_PREG) {
            uint16_t bt = (uint16_t)reg_bit(ins->ops[3].u.preg);
            uint16_t bf = (uint16_t)reg_bit(ins->ops[4].u.preg);
            new_u8  = (((*u8  & bt) != 0u) && ((*u8  & bf) != 0u));
            new_u16 = (((*u16 & bt) != 0u) && ((*u16 & bf) != 0u));
            new_nz  = (((*nz  & bt) != 0u) && ((*nz  & bf) != 0u));
        } else if (ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET) {
            new_u8  = true;
            new_u16 = true;
        } else if (ins->op == MI_T2_ADDI && ins->aux_id == 0u && ins->op_count >= 3u &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_IMM &&
                   ins->ops[2].u.imm == -1) {
            uint16_t bs = (uint16_t)reg_bit(ins->ops[1].u.preg);
            if ((*nz & bs) != 0u) {
                if ((*u8 & bs) != 0u)       { new_u8 = true; new_u16 = true; }
                else if ((*u16 & bs) != 0u) { new_u16 = true; }
            }
        }
    }
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && ins->ops[k].u.preg < 16u) {
            uint16_t bm = (uint16_t)reg_bit(ins->ops[k].u.preg);
            *u8  &= (uint16_t)~bm;
            *u16 &= (uint16_t)~bm;
            *nz  &= (uint16_t)~bm;
        }
    }
    if (d != MREG_NONE) {
        uint16_t db = (uint16_t)reg_bit(d);
        if (new_u8)  *u8  |= db;
        if (new_u16) *u16 |= db;
        if (new_nz)  *nz  |= db;
    }
}

static void t1_apply_range_after(T1AsmCtx *ctx, const MInst *ins,
                                 uint16_t pre_u8, uint16_t pre_u16, uint16_t pre_nz) {
    if (ins->op == MI_NOP || ins->is_call || ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND ||
        ins->op == MI_T2_POP || ins->op == MI_T2_ATOMIC_LD || ins->op == MI_T2_ATOMIC_ST ||
        ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS ||
        ins->op == MI_T2_SWITCH_TBL || ins->op == MI_T2_B || ins->op == MI_T2_RET ||
        ins->op == MI_T2_TRAP) {
        return;
    }
    uint16_t post_u8 = pre_u8, post_u16 = pre_u16, post_nz = pre_nz;
    t1_step_val_range(ins, &post_u8, &post_u16, &post_nz);
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && ins->ops[k].u.preg < 16u) {
            uint16_t bm = (uint16_t)reg_bit(ins->ops[k].u.preg);
            ctx->val_u8  = (uint16_t)((ctx->val_u8  & ~bm) | (post_u8  & bm));
            ctx->val_u16 = (uint16_t)((ctx->val_u16 & ~bm) | (post_u16 & bm));
            ctx->val_nz  = (uint16_t)((ctx->val_nz  & ~bm) | (post_nz  & bm));
        }
    }
}

static void t1_compute_val_ranges(const MFunc *mf, uint16_t **out_u8,
                                  uint16_t **out_u16, uint16_t **out_nz) {
    uint32_t nb = mf->blocks.len;
    uint16_t *u8_in  = (uint16_t *)malloc(((size_t)nb + 1u) * sizeof(uint16_t));
    uint16_t *u16_in = (uint16_t *)malloc(((size_t)nb + 1u) * sizeof(uint16_t));
    uint16_t *nz_in  = (uint16_t *)malloc(((size_t)nb + 1u) * sizeof(uint16_t));
    uint8_t  *reach  = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    if (!u8_in || !u16_in || !nz_in || !reach) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        u8_in[b]  = (b == 0u) ? 0u : 0xFFFFu;
        u16_in[b] = (b == 0u) ? 0u : 0xFFFFu;
        nz_in[b]  = (b == 0u) ? 0u : 0xFFFFu;
    }
    if (nb > 0u) reach[0] = 1u;

    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!reach[b]) continue;
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t cu8 = u8_in[b], cu16 = u16_in[b], cnz = nz_in[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                t1_step_val_range(&blk->insts.data[j], &cu8, &cu16, &cnz);
            }

            uint32_t ref_t = UINT32_MAX, ref_f = UINT32_MAX;
            uint16_t tu8 = cu8, tu16 = cu16, tnz = cnz;
            uint16_t fu8 = cu8, fu16 = cu16, fnz = cnz;
            if (blk->insts.len >= 2u) {
                const MInst *cb = &blk->insts.data[blk->insts.len - 2u];
                const MInst *ub = &blk->insts.data[blk->insts.len - 1u];
                uint8_t btgt = 0u;
                if (arm_is_cond_br(cb->op, &btgt) && ub->op == MI_T2_B &&
                    cb->op_count > btgt && cb->ops[btgt].kind == MOP_BLOCK &&
                    ub->op_count >= 1u && ub->ops[0].kind == MOP_BLOCK &&
                    cb->ops[0].kind == MOP_PREG && cb->ops[0].u.preg < 16u) {
                    uint32_t tt = cb->ops[btgt].u.block_id;
                    uint32_t tf = ub->ops[0].u.block_id;
                    if (tt < nb && tf < nb && tt != tf) {
                        uint16_t rb = (uint16_t)reg_bit(cb->ops[0].u.preg);
                        if (cb->op == MI_T2_BR_Z) {
                            ref_t = tt; ref_f = tf;
                            tu8 |= rb; tu16 |= rb;
                            fnz |= rb;
                        } else if (cb->op == MI_T2_BR_NZ) {
                            ref_t = tt; ref_f = tf;
                            tnz |= rb;
                            fu8 |= rb; fu16 |= rb;
                        } else if (cb->op == MI_T2_BCI && cb->op_count >= 4u &&
                                   cb->ops[1].kind == MOP_IMM) {
                            uint32_t imm = (uint32_t)cb->ops[1].u.imm;
                            MCond cc = cb->ops[2].u.cond;
                            if (imm == 0u && cc == MCOND_EQ) {
                                ref_t = tt; ref_f = tf;
                                tu8 |= rb; tu16 |= rb;
                                fnz |= rb;
                            } else if (imm == 0u && cc == MCOND_NE) {
                                ref_t = tt; ref_f = tf;
                                tnz |= rb;
                                fu8 |= rb; fu16 |= rb;
                            } else if (imm == 0u && (cc == MCOND_HI || cc == MCOND_GT)) {
                                ref_t = tt; ref_f = tf;
                                tnz |= rb;
                            } else if (cc == MCOND_CC || cc == MCOND_LS) {
                                uint32_t hi_v = (cc == MCOND_CC) ? (imm > 0u ? imm - 1u : 0u) : imm;
                                if (!(cc == MCOND_CC && imm == 0u)) {
                                    ref_t = tt; ref_f = tf;
                                    if (hi_v <= 0xFFu)        { tu8 |= rb; tu16 |= rb; }
                                    else if (hi_v <= 0xFFFFu) { tu16 |= rb; }
                                }
                            }
                        }
                    }
                }
            }

            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t s = blk->succs.data[si];
                if (s >= nb) continue;
                uint16_t eu8 = cu8, eu16 = cu16, enz = cnz;
                if (s == ref_t)      { eu8 = tu8; eu16 = tu16; enz = tnz; }
                else if (s == ref_f) { eu8 = fu8; eu16 = fu16; enz = fnz; }
                uint16_t nu8  = (uint16_t)(u8_in[s]  & eu8);
                uint16_t nu16 = (uint16_t)(u16_in[s] & eu16);
                uint16_t nnz  = (uint16_t)(nz_in[s]  & enz);
                if (!reach[s] || nu8 != u8_in[s] || nu16 != u16_in[s] || nnz != nz_in[s]) {
                    reach[s]  = 1u;
                    u8_in[s]  = nu8;
                    u16_in[s] = nu16;
                    nz_in[s]  = nnz;
                    changed   = true;
                }
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_T2_SWITCH_TBL && ins->op_count >= 2u &&
                    ins->ops[1].kind == MOP_JTABLE) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
                    for (uint32_t k = 0u; k <= jt->num_entries; ++k) {
                        uint32_t s = (k == jt->num_entries) ? jt->default_blk : jt->targets[k];
                        if (s >= nb) continue;
                        uint16_t nu8  = (uint16_t)(u8_in[s]  & cu8);
                        uint16_t nu16 = (uint16_t)(u16_in[s] & cu16);
                        uint16_t nnz  = (uint16_t)(nz_in[s]  & cnz);
                        if (!reach[s] || nu8 != u8_in[s] || nu16 != u16_in[s] || nnz != nz_in[s]) {
                            reach[s]  = 1u;
                            u8_in[s]  = nu8;
                            u16_in[s] = nu16;
                            nz_in[s]  = nnz;
                            changed   = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!reach[b]) { u8_in[b] = 0u; u16_in[b] = 0u; nz_in[b] = 0u; }
    }
    free(reach);
    *out_u8  = u8_in;
    *out_u16 = u16_in;
    *out_nz  = nz_in;
}

/* Try to eliminate phi-copy back-edge trampolines in both polarities:
 *   cmp ...; b<cc> exit; [edge:] mov*1..4; b loop  ==>  cmp ...; mov*1..4; b<!cc> loop; [b exit]
 *   cmp ...; b<cc> edge; b exit (edge: mov*1..4; b loop) ==> cmp ...; mov*1..4; b<cc> loop; [b exit]
 * Safe on ARMv6-M because `mov rd, rm` preserves APSR flags. */
static bool t1_try_emit_phi_backedge(T1AsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                                     const MBlock *blk, uint32_t b, uint32_t next_live,
                                     const uint64_t *live_in, uint32_t j, uint32_t nxt,
                                     uint8_t *skip, PirDwarfLocState *loc_st) {
    uint32_t ninst = blk->insts.len;
    const MInst *ins = &blk->insts.data[j];
    uint8_t tgt_idx = 0u;
    if (!arm_is_cond_br(ins->op, &tgt_idx) || ins->op_count <= tgt_idx ||
        ins->ops[tgt_idx].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t t_true = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
    if (t_true >= mf->blocks.len) return false;

    uint32_t exit_blk   = t_true;
    bool invert_br      = true;
    const MBlock *copy_blk = blk;
    uint32_t copy_start = nxt;
    uint32_t copy_end_n = ninst;
    uint32_t edge_blk   = UINT32_MAX;
    bool consume_nxt_br = false;

    if (nxt == ninst) {
        if (next_live < mf->blocks.len && next_live > b && next_live != exit_blk &&
            (!ctx->blk_skip || !ctx->blk_skip[next_live])) {
            edge_blk = next_live;
        } else {
            return false;
        }
    } else if (blk->insts.data[nxt].op == MI_T2_B &&
               blk->insts.data[nxt].op_count >= 1u &&
               blk->insts.data[nxt].ops[0].kind == MOP_BLOCK) {
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt == ninst) {
            uint32_t t_false = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
            if (t_false < mf->blocks.len && t_false != t_true) {
                if (t_false > b && (!ctx->blk_skip || !ctx->blk_skip[t_false])) {
                    edge_blk       = t_false;
                    consume_nxt_br = true;
                }
            }
        }
    }

    if (edge_blk != UINT32_MAX) {
        copy_blk   = &mf->blocks.data[edge_blk];
        copy_start = 0u;
        copy_end_n = copy_blk->insts.len;
    }

    bool matched = false;
    uint32_t dst_mask = 0u, use_mask = 0u, p = 0u, loop_blk = UINT32_MAX;
    for (int pol = 0; pol < 2 && !matched; ++pol) {
        if (pol == 1) {
            if (!(nxt < ninst && blk->insts.data[nxt].op == MI_T2_B &&
                  blk->insts.data[nxt].op_count >= 1u &&
                  blk->insts.data[nxt].ops[0].kind == MOP_BLOCK)) {
                break;
            }
            uint32_t after_nxt = nxt + 1u;
            while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
            if (after_nxt != ninst) break;
            uint32_t t_false = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
            if (t_false >= mf->blocks.len || t_false == t_true) break;
            if (ctx->blk_skip && ctx->blk_skip[t_true]) break;
            edge_blk       = t_true;
            exit_blk       = t_false;
            invert_br      = false;
            consume_nxt_br = true;
            copy_blk       = &mf->blocks.data[edge_blk];
            copy_start     = 0u;
            copy_end_n     = copy_blk->insts.len;
        }
        uint32_t ncopy = 0u;
        dst_mask = 0u;
        use_mask = 0u;
        p = copy_start;
        while (p < copy_end_n) {
            if ((edge_blk == UINT32_MAX && skip[p]) || copy_blk->insts.data[p].op == MI_NOP) {
                p++;
                continue;
            }
            const MInst *ci = &copy_blk->insts.data[p];
            if (ci->op != MI_T2_MOV || ci->op_count != 2u ||
                ci->ops[0].kind != MOP_PREG || ci->ops[1].kind != MOP_PREG ||
                ci->ops[0].u.preg >= 16u || ci->ops[0].u.preg == T2_SP ||
                ci->ops[0].u.preg == T2_PC) {
                break;
            }
            MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
            if (d != s) {
                if (ncopy >= 4u) { ncopy = 0u; break; }
                dst_mask |= reg_bit(d);
                use_mask |= reg_bit(s);
                ncopy++;
            }
            p++;
        }
        if (ncopy == 0u || p >= copy_end_n) continue;
        const MInst *tail_b = &copy_blk->insts.data[p];
        if (tail_b->op != MI_T2_B || tail_b->op_count < 1u || tail_b->ops[0].kind != MOP_BLOCK) {
            continue;
        }
        uint32_t after_b = p + 1u;
        while (after_b < copy_end_n &&
               (edge_blk == UINT32_MAX ? skip[after_b] != 0u : copy_blk->insts.data[after_b].op == MI_NOP)) {
            after_b++;
        }
        if (after_b != copy_end_n) continue;

        loop_blk = redir_blk(ctx, tail_b->ops[0].u.block_id);
        if (loop_blk > b || loop_blk == exit_blk) continue;
        if ((dst_mask & live_in[exit_blk]) != 0u) continue;
        if (!t1_can_b8_blk(ctx, loop_blk)) continue;
        matched = true;
    }
    if (!matched) return false;

    /* Ensure emit_cond_cmp and far branch stubs cannot clobber phi source or destination regs. */
    ctx->cur_live_after |= use_mask | dst_mask;
    pir_asm_emit_dwarf_loc(ctx->base.out, mod, mf->pir_fn, loc_st, ins->loc_idx);
    MCond cc = MCOND_EQ;
    emit_cond_cmp(ctx, ins, &cc);
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_blk->insts.data[q].op == MI_NOP) continue;
        const MInst *ci = &copy_blk->insts.data[q];
        MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
        if (d != s) {
            fprintf(ctx->base.out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            note_bytes(ctx, 2u);
        }
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    emit_cond_branch_blk(ctx, mf, invert_br ? pir_asm_invert_cond(cc) : cc, loop_blk);

    uint32_t fall_blk = next_live;
    if (edge_blk != UINT32_MAX) {
        bool can_skip_edge = (edge_blk > b &&
                              mf->blocks.data[edge_blk].preds.len == 1u &&
                              mf->blocks.data[edge_blk].preds.data[0] == b);
        if (can_skip_edge && ctx->blk_skip) ctx->blk_skip[edge_blk] = true;
        if (consume_nxt_br) skip[nxt] = 1u;
        if (can_skip_edge && edge_blk == next_live) {
            fall_blk = next_live + 1u;
            while (fall_blk < mf->blocks.len && ctx->blk_skip && ctx->blk_skip[fall_blk]) {
                fall_blk++;
            }
        }
    } else {
        skip[p] = 1u;
    }
    if (exit_blk != fall_blk) {
        emit_branch_blk(ctx, mf, exit_blk);
    }
    maybe_flush_ltorg(ctx, exit_blk != fall_blk);
    return true;
}

/* Check if `ins` reads `reg` and is a simple low-reg ALU/branch/store op where replacing
 * `reg` (which is high) with a low reg `lo_tmp` makes execution cheaper and exact. */
static bool t1_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    T1AsmCtx *ctx = (T1AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    ctx->blk_redir         = blk_redir;
    ctx->blk_skip          = blk_skip;
    ctx->lit_count         = 0u;
    ctx->lit_est_bytes     = 0u;
    ctx->cur_emitted_bytes = 0u;

    uint64_t ret_live = arm_ret_live_mask(mf);
    uint64_t *live_in = arm_compute_live_in(mf, ret_live);
    uint16_t *u8_in = NULL, *u16_in = NULL, *nz_in = NULL;
    t1_compute_val_ranges(mf, &u8_in, &u16_in, &nz_in);
    ctx->saved_lo_mask = 0u;
    ctx->has_fixed_fp  = t1_check_fixed_fp(mf, &ctx->saved_lo_mask);

    /* Compute conservative per-block byte offsets for exact branch range selection. */
    uint32_t *blk_off        = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *blk_size       = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *actual_blk_est = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    bool     *blk_in_loop    = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    if (!blk_off || !blk_size || !actual_blk_est || !blk_in_loop) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            uint32_t sb = blk->succs.data[s];
            if (sb >= nb) continue;
            uint32_t tb = redir_blk(ctx, sb);
            if (tb <= b) {
                for (uint32_t k = tb; k <= b; ++k) {
                    blk_in_loop[k] = true;
                }
            }
        }
    }
    uint32_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur_off;
        if (b > 0u && blk_skip && blk_skip[b]) {
            blk_size[b] = 0u;
            continue;
        }
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t bsz = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *mi = &blk->insts.data[j];
            bsz += ((mi->op == MI_T2_ADD || mi->op == MI_T2_SUB) && mi->aux_id == 8u)
                   ? 32u : t1_max_inst_bytes(ctx->has_fixed_fp, mf, mi);
        }
        bsz += 8u; /* safety slack for possible .ltorg alignment */
        blk_size[b] = bsz;
        cur_off += bsz;
    }
    blk_off[nb] = cur_off;
    ctx->blk_off        = blk_off;
    ctx->blk_size       = blk_size;
    ctx->blk_in_loop    = blk_in_loop;
    ctx->actual_blk_est = actual_blk_est;

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "%", pir_asm_arm32_needs_sym_quote);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        actual_blk_est[b] = ctx->cur_emitted_bytes;
        ctx->cur_blk = b;
        inv_flags(ctx);
        inv_cache(ctx);
        ctx->val_u8         = u8_in[b];
        ctx->val_u16        = u16_in[b];
        ctx->val_nz         = nz_in[b];
        ctx->fp_sp_valid    = (b > 0u) && ctx->has_fixed_fp;
        ctx->cur_sp_from_fp = ctx->fp_sp_valid ? -(int64_t)mf->local_frame_size : 0;

        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        uint32_t ninst = blk->insts.len;
        uint8_t  skip_buf[256];
        uint32_t live_after_buf[256];
        MInst    work_buf[256];
        uint8_t  *skip       = skip_buf;
        uint32_t *live_after = live_after_buf;
        MInst    *work       = work_buf;
        if (ninst > 256u) {
            skip       = (uint8_t *)calloc((size_t)ninst, sizeof(uint8_t));
            live_after = (uint32_t *)malloc((size_t)ninst * sizeof(uint32_t));
            work       = (MInst *)malloc((size_t)ninst * sizeof(MInst));
            if (!skip || !live_after || !work) abort();
        } else if (ninst > 0u) {
            memset(skip_buf, 0, (size_t)ninst);
        }
        if (ninst > 0u) {
            memcpy(work, blk->insts.data, (size_t)ninst * sizeof(MInst));
        }
        MBlock wblk = *blk;
        wblk.insts.data = work;
        blk = &wblk;

        /* Compute exact live_after[j] for every instruction in this block. */
        uint64_t live = 0u;
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            uint32_t sb = blk->succs.data[s];
            if (sb < nb) live |= live_in[sb];
        }
        for (uint32_t j = ninst; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_SWITCH_TBL && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_JTABLE) {
                const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
                if (jt->default_blk < nb) live |= live_in[jt->default_blk];
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    if (jt->targets[k] < nb) live |= live_in[jt->targets[k]];
                }
            }
            live_after[j] = (uint32_t)(live & 0xFFFFu);
            live = arm_live_step_inst(ins, live, ret_live);
        }

        for (uint32_t j = 0u; j < ninst; ++j) {
            if (skip[j]) continue;
            const MInst *ins = &blk->insts.data[j];
            ctx->cur_live_after = live_after[j];

            /* Update FP-SP tracking on prologue/epilogue/call SP ops. */
            if (b == 0u && ctx->has_fixed_fp && !ctx->fp_sp_valid &&
                ins->op == MI_T2_MOV && ins->ops[0].u.preg == T2_FP_REG &&
                ins->ops[1].u.preg == T2_SP) {
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                emit_inst(ctx, mf, ins);
                ctx->fp_sp_valid    = true;
                ctx->cur_sp_from_fp = 0;
                continue;
            }
            if (ins->op == MI_T2_MOV && ins->ops[0].u.preg == T2_SP &&
                ins->ops[1].u.preg == T2_FP_REG) {
                ctx->fp_sp_valid = false;
            } else if (ins->op == MI_T2_POP) {
                ctx->fp_sp_valid = false;
            } else if (ins->op == MI_T2_ADJ_SP && ctx->fp_sp_valid) {
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                emit_inst(ctx, mf, ins);
                ctx->cur_sp_from_fp += ins->ops[0].u.imm;
                continue;
            }

            /* 1. Dead pure instruction elimination (when dst is not live after j). */
            if (arm_is_pure_def_op(ins->op) &&
                !((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) &&
                  (ins->aux_id == 6u || ins->aux_id == 8u)) &&
                ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg dr = ins->ops[0].u.preg;
                if (dr != T2_SP && (!ctx->has_fixed_fp || dr != T2_FP_REG) &&
                    (live_after[j] & reg_bit(dr)) == 0u) {
                    continue;
                }
            }

            /* 2. Fallthrough elimination for final unconditional branch. */
            if (ins->op == MI_T2_B && j + 1u == ninst) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_live) continue;
            }

            /* 2b. Native Thumb-1 overflow ALU (aux_id==8) + BR_Z/BR_NZ -> adds/subs + bvs/bvc/bcs/bcc! */
            if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) &&
                ins->aux_id == 8u && ins->op_count == 4u) {
                uint32_t scan = j + 1u;
                while (scan < ninst && skip[scan]) scan++;
                if (scan < ninst) {
                    const MInst *br = &blk->insts.data[scan];
                    MPReg dov = ins->ops[1].u.preg;
                    if ((br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) &&
                        br->ops[0].u.preg == dov && br->ops[1].kind == MOP_BLOCK &&
                        ((live_after[scan] & reg_bit(dov)) == 0u || br->aux_id == 1u)) {
                        bool is_add = (ins->op == MI_T2_ADD);
                        MPReg d = ins->ops[0].u.preg;
                        MPReg a = ins->ops[2].u.preg;
                        bool b_is_reg = (ins->ops[3].kind == MOP_PREG);
                        MPReg b_reg = b_is_reg ? ins->ops[3].u.preg : MREG_NONE;
                        uint32_t imm = b_is_reg ? 0u : (uint32_t)ins->ops[3].u.imm;
                        ctx->cur_live_after = live_after[j] & ~reg_bit(dov);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        inv_cache(ctx);
                        inv_flags(ctx);
                        uint32_t avoid = reg_bit(d) | reg_bit(a) | (b_is_reg ? reg_bit(b_reg) : 0u);
                        uint32_t save = 0u;
                        MPReg ld = d, la = a, lb = b_reg;
                        if (!is_lo(d)) {
                            bool np = false;
                            ld = pick_scratch_lo(ctx, avoid, &np);
                            avoid |= reg_bit(ld);
                            if (np) save |= reg_bit(ld);
                        }
                        if (!is_lo(a)) {
                            bool np = false;
                            la = pick_scratch_lo(ctx, avoid, &np);
                            avoid |= reg_bit(la);
                            if (np) save |= reg_bit(la);
                        }
                        if (b_is_reg && !is_lo(b_reg)) {
                            if (b_reg == a) {
                                lb = la;
                            } else {
                                bool np = false;
                                lb = pick_scratch_lo(ctx, avoid, &np);
                                avoid |= reg_bit(lb);
                                if (np) save |= reg_bit(lb);
                            }
                        }
                        if (save != 0u) emit_push_mask(ctx, save);
                        if (!is_lo(a)) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(la), gp_name(a));
                            note_bytes(ctx, 2u);
                        }
                        if (b_is_reg && !is_lo(b_reg) && b_reg != a) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(lb), gp_name(b_reg));
                            note_bytes(ctx, 2u);
                        }
                        if (!b_is_reg) {
                            if (imm <= 7u) {
                                fprintf(out, "\t%s %s, %s, #%u\n", is_add ? "adds" : "subs",
                                        gp_name(ld), gp_name(la), (unsigned)imm);
                                note_bytes(ctx, 2u);
                            } else {
                                if (ld != la) {
                                    fprintf(out, "\tmov %s, %s\n", gp_name(ld), gp_name(la));
                                    note_bytes(ctx, 2u);
                                }
                                fprintf(out, "\t%s %s, #%u\n", is_add ? "adds" : "subs",
                                        gp_name(ld), (unsigned)imm);
                                note_bytes(ctx, 2u);
                            }
                        } else {
                            fprintf(out, "\t%s %s, %s, %s\n", is_add ? "adds" : "subs",
                                    gp_name(ld), gp_name(la), gp_name(lb));
                            note_bytes(ctx, 2u);
                        }
                        if (!is_lo(d)) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(ld));
                            note_bytes(ctx, 2u);
                        }
                        if (save != 0u) emit_pop_mask(ctx, save);

                        MCond ovf_cc = ins->is_signed ? MCOND_VS : (is_add ? MCOND_CS : MCOND_CC);
                        MCond br_cc  = (br->op == MI_T2_BR_NZ) ? ovf_cc : pir_asm_invert_cond(ovf_cc);
                        uint32_t t_true = redir_blk(ctx, br->ops[1].u.block_id);
                        uint32_t nxt_b = scan + 1u;
                        while (nxt_b < ninst && skip[nxt_b]) nxt_b++;
                        if (nxt_b < ninst && blk->insts.data[nxt_b].op == MI_T2_B) {
                            uint32_t after_b = nxt_b + 1u;
                            while (after_b < ninst && skip[after_b]) after_b++;
                            if (after_b == ninst) {
                                uint32_t t_false = redir_blk(ctx, blk->insts.data[nxt_b].ops[0].u.block_id);
                                bool inv_fall = (t_true == next_live);
                                bool inv_back = (t_false <= b && (t_true > b || t_true < t_false) &&
                                                 t1_can_b8_blk(ctx, t_false));
                                if (inv_fall || inv_back) {
                                    emit_cond_branch_blk(ctx, mf, pir_asm_invert_cond(br_cc), t_false);
                                    if (t_true != next_live) {
                                        emit_branch_blk(ctx, mf, t_true);
                                    }
                                    skip[scan]  = 1u;
                                    skip[nxt_b] = 1u;
                                    maybe_flush_ltorg(ctx, t_true != next_live);
                                    continue;
                                }
                            }
                        }
                        emit_cond_branch_blk(ctx, mf, br_cc, t_true);
                        skip[scan] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }
            }

            /* 2c. Fuse CMP_SET/CMPI_SET + SELECT -> direct CMP_SELECT (3-4 insns instead of 7!),
             *     and CMP_SET/CMPI_SET + BR_Z/BR_NZ -> direct BC/BCI! */
            if ((ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET) &&
                ins->op_count == 4u && ins->ops[0].kind == MOP_PREG &&
                j + 1u < ninst && !skip[j + 1u]) {
                const MInst *nxt_c = &blk->insts.data[j + 1u];
                MPReg c_reg = ins->ops[0].u.preg;
                if (nxt_c->op == MI_T2_SELECT && nxt_c->op_count == 4u &&
                    nxt_c->ops[1].kind == MOP_PREG && nxt_c->ops[1].u.preg == c_reg &&
                    nxt_c->ops[2].kind == MOP_PREG && nxt_c->ops[2].u.preg != c_reg &&
                    nxt_c->ops[3].kind == MOP_PREG && nxt_c->ops[3].u.preg != c_reg &&
                    (nxt_c->ops[0].u.preg == c_reg || (live_after[j + 1u] & reg_bit(c_reg)) == 0u)) {
                    MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, ins->loc_idx);
                    cs.aux_id   = (uint32_t)ins->ops[3].u.cond;
                    cs.aux_id2  = 0u;
                    cs.op_count = 5u;
                    cs.ops[0]   = nxt_c->ops[0];
                    cs.ops[1]   = ins->ops[1];
                    cs.ops[2]   = ins->ops[2];
                    cs.ops[3]   = nxt_c->ops[2];
                    cs.ops[4]   = nxt_c->ops[3];
                    ctx->cur_live_after = live_after[j + 1u];
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    emit_inst(ctx, mf, &cs);
                    skip[j + 1u] = 1u;
                    maybe_flush_ltorg(ctx, false);
                    continue;
                }
                if ((nxt_c->op == MI_T2_BR_Z || nxt_c->op == MI_T2_BR_NZ) &&
                    nxt_c->op_count == 2u && nxt_c->ops[0].kind == MOP_PREG &&
                    nxt_c->ops[0].u.preg == c_reg && nxt_c->ops[1].kind == MOP_BLOCK &&
                    (live_after[j + 1u] & reg_bit(c_reg)) == 0u) {
                    MCond cc = ins->ops[3].u.cond;
                    MCond br_cc = (nxt_c->op == MI_T2_BR_NZ) ? cc : pir_asm_invert_cond(cc);
                    MOpcode bop = (ins->op == MI_T2_CMP_SET) ? MI_T2_BC : MI_T2_BCI;
                    MInst f_br = minst_make_4(bop, 4u, ins->loc_idx,
                                              ins->ops[1], ins->ops[2], mop_cond(br_cc), nxt_c->ops[1]);
                    work[j + 1u] = f_br;
                    inv_cache_reg(ctx, c_reg);
                    continue;
                }
            }

            /* 2d. Redundant uxtb/uxth and `subs r, s, #k; uxtb t, r; cmp t, #0; bne/beq` elision */
            {
                uint8_t ext_w = 0u;
                if (ins->op == MI_T2_EXT && !ins->is_signed &&
                    (ins->width == 1u || ins->width == 2u) &&
                    ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG) {
                    ext_w = ins->width;
                } else if (ins->op == MI_T2_ANDI && ins->op_count >= 3u &&
                           ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                           ins->ops[2].kind == MOP_IMM) {
                    uint32_t m = (uint32_t)ins->ops[2].u.imm;
                    if (m == 0xFFu)        ext_w = 1u;
                    else if (m == 0xFFFFu) ext_w = 2u;
                }
                if (ext_w != 0u) {
                    MPReg d = ins->ops[0].u.preg;
                    MPReg s = ins->ops[1].u.preg;
                    bool already_narrow = (ext_w == 1u) ? ((ctx->val_u8  & reg_bit(s)) != 0u)
                                                        : ((ctx->val_u16 & reg_bit(s)) != 0u);
                    if (already_narrow) {
                        if (d == s) {
                            continue;
                        }
                        uint32_t j1 = j + 1u;
                        while (j1 < ninst && skip[j1]) j1++;
                        if (j1 < ninst && (live_after[j1] & reg_bit(d)) == 0u) {
                            const MInst *br = &blk->insts.data[j1];
                            uint8_t btgt = 0u;
                            if (arm_is_cond_br(br->op, &btgt) &&
                                !(br->op == MI_T2_BC && br->aux_id != 0u) &&
                                t1_can_subst_hi_use(br, d)) {
                                work[j1] = t1_replace_reg(br, d, s, false, true);
                                inv_cache_reg(ctx, d);
                                continue;
                            }
                        }
                    }
                }
            }
            if (ins->op == MI_T2_ADDI && ins->aux_id == 0u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM &&
                is_lo(ins->ops[0].u.preg) && is_lo(ins->ops[1].u.preg)) {
                MPReg d = ins->ops[0].u.preg;
                MPReg s = ins->ops[1].u.preg;
                int64_t imm = ins->ops[2].u.imm;
                if (imm < 0 && ((-imm) <= 7 || (d == s && (-imm) <= 255))) {
                    uint32_t j1 = j + 1u;
                    while (j1 < ninst && skip[j1]) j1++;
                    uint32_t j2 = (j1 < ninst) ? (j1 + 1u) : ninst;
                    while (j2 < ninst && skip[j2]) j2++;
                    if (j2 < ninst) {
                        const MInst *i1 = &blk->insts.data[j1];
                        const MInst *i2 = &blk->insts.data[j2];
                        uint8_t ew = 0u;
                        if (i1->op == MI_T2_EXT && !i1->is_signed &&
                            (i1->width == 1u || i1->width == 2u) &&
                            i1->op_count >= 2u && i1->ops[0].kind == MOP_PREG &&
                            i1->ops[1].kind == MOP_PREG && i1->ops[1].u.preg == d) {
                            ew = i1->width;
                        } else if (i1->op == MI_T2_ANDI && i1->op_count >= 3u &&
                                   i1->ops[0].kind == MOP_PREG && i1->ops[1].kind == MOP_PREG &&
                                   i1->ops[2].kind == MOP_IMM && i1->ops[1].u.preg == d) {
                            uint32_t m = (uint32_t)i1->ops[2].u.imm;
                            if (m == 0xFFu)        ew = 1u;
                            else if (m == 0xFFFFu) ew = 2u;
                        }
                        bool src_in_range = (ew == 1u) ? ((ctx->val_u8  & reg_bit(s)) != 0u)
                                          : (ew == 2u) ? ((ctx->val_u16 & reg_bit(s)) != 0u) : false;
                        if (src_in_range) {
                            MPReg t = i1->ops[0].u.preg;
                            bool is_zbr = ((i2->op == MI_T2_BR_Z || i2->op == MI_T2_BR_NZ) &&
                                           i2->op_count >= 2u && i2->ops[0].kind == MOP_PREG &&
                                           i2->ops[0].u.preg == t) ||
                                          (i2->op == MI_T2_BCI && i2->op_count >= 4u &&
                                           i2->ops[0].kind == MOP_PREG && i2->ops[0].u.preg == t &&
                                           i2->ops[1].kind == MOP_IMM && i2->ops[1].u.imm == 0 &&
                                           (i2->ops[2].u.cond == MCOND_EQ || i2->ops[2].u.cond == MCOND_NE));
                            if (is_zbr && (live_after[j2] & reg_bit(t)) == 0u) {
                                uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
                                skip[j1] = 1u;
                                work[j2].ops[0] = mop_preg_use(d);
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                emit_inst(ctx, mf, ins);
                                t1_apply_range_after(ctx, ins, pre_u8, pre_u16, pre_nz);
                                maybe_flush_ltorg(ctx, false);
                                continue;
                            }
                        }
                    }
                }
            }

            /* 3. Post-increment peephole (e.g. rle_decode: out[o++] = in[i++]):
             *    uxth r, s; adds r, r, #1; mov s2, r; subs r, r, #1; uxth r, r
             *    ==> uxth r, s; adds s2, r, #1  (saves 3 insns!) */
            if (j + 4u < ninst &&
                ins->op == MI_T2_EXT && !ins->is_signed && ins->width == 2u &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u] && !skip[j + 4u]) {
                const MInst *i1 = &blk->insts.data[j + 1u];
                const MInst *i2 = &blk->insts.data[j + 2u];
                const MInst *i3 = &blk->insts.data[j + 3u];
                const MInst *i4 = &blk->insts.data[j + 4u];
                MPReg r  = ins->ops[0].u.preg;
                MPReg s  = ins->ops[1].u.preg;
                if (is_lo(r) && is_lo(s) &&
                    i1->op == MI_T2_ADDI && i1->aux_id == 0u && i1->ops[0].u.preg == r && i1->ops[1].u.preg == r && i1->ops[2].u.imm == 1 &&
                    i2->op == MI_T2_MOV  && i2->ops[1].u.preg == r && i2->ops[0].u.preg != r &&
                    i3->op == MI_T2_ADDI && i3->aux_id == 0u && i3->ops[0].u.preg == r && i3->ops[1].u.preg == r && i3->ops[2].u.imm == -1 &&
                    i4->op == MI_T2_EXT  && !i4->is_signed && i4->width == 2u &&
                    i4->ops[0].u.preg == r && i4->ops[1].u.preg == r) {
                    MPReg s2 = i2->ops[0].u.preg;
                    ctx->cur_live_after = live_after[j + 4u];
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fprintf(out, "\tuxth %s, %s\n", gp_name(r), gp_name(s));
                    note_bytes(ctx, 2u);
                    inv_cache_reg(ctx, r);
                    if (ctx->last_z_reg == r) inv_flags(ctx);
                    emit_add_imm32(ctx, s2, r, 1);
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = skip[j + 4u] = 1u;
                    continue;
                }
            }
            /* 3b. 4-insn post-inc `rle_decode` peephole (when leading uxth was already elided):
             *    adds r, s, #1; mov s2, r; subs r, r, #1; uxth r, r (r != s, s2 != r)
             *    ==> uxth r, s; adds s2, s, #1 */
            if (j + 3u < ninst &&
                ins->op == MI_T2_ADDI && ins->aux_id == 0u && ins->ops[2].u.imm == 1 &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                const MInst *i1 = &blk->insts.data[j + 1u];
                const MInst *i2 = &blk->insts.data[j + 2u];
                const MInst *i3 = &blk->insts.data[j + 3u];
                MPReg r = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (is_lo(r) && is_lo(s) && r != s &&
                    i1->op == MI_T2_MOV  && i1->ops[1].u.preg == r && i1->ops[0].u.preg != r &&
                    is_lo(i1->ops[0].u.preg) &&
                    i2->op == MI_T2_ADDI && i2->aux_id == 0u && i2->ops[0].u.preg == r &&
                    i2->ops[1].u.preg == r && i2->ops[2].u.imm == -1 &&
                    i3->op == MI_T2_EXT  && !i3->is_signed && i3->width == 2u &&
                    i3->ops[0].u.preg == r && i3->ops[1].u.preg == r) {
                    MPReg s2 = i1->ops[0].u.preg;
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fprintf(out, "\tuxth %s, %s\n", gp_name(r), gp_name(s));
                    fprintf(out, "\tadds %s, %s, #1\n", gp_name(s2), gp_name(s));
                    note_bytes(ctx, 4u);
                    inv_cache_reg(ctx, r);
                    inv_cache_reg(ctx, s2);
                    set_z_flag(ctx, s2, false);
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                    continue;
                }
            }

            /* 4. AES xtime / bit-test select pattern:
             *    4a (5 insns): LI hi0, (1<<k); AND d, src, hi0; LI r2, imm2; LI r3, imm3; SELECT d, d, tv, fv
             *    4b (4 insns): ANDI d, src, (1<<k); LI r2, imm2; LI r3, imm3; SELECT d, d, tv, fv
             *    4c (3 insns): LI r2, imm2; LI r3, imm3; SELECT d_lo, c, tv, fv (both imms dead after select) */
            if (j + 2u < ninst) {
                bool matched_bit_sel = false;
                uint32_t mask = 0u;
                MPReg d = MREG_NONE, src = MREG_NONE;
                uint32_t li_idx = 0u;

                /* 4a: 5-insn LI + AND + LI + LI + SELECT */
                if (j + 4u < ninst && ins->op == MI_T2_LI && !is_lo(ins->ops[0].u.preg) &&
                    !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u] && !skip[j + 4u]) {
                    MPReg hi0 = ins->ops[0].u.preg;
                    uint32_t m = (uint32_t)ins->ops[1].u.imm;
                    const MInst *i1 = &blk->insts.data[j + 1u];
                    if (m != 0u && (m & (m - 1u)) == 0u &&
                        i1->op == MI_T2_AND && i1->aux_lane2 == 0u && is_lo(i1->ops[0].u.preg) &&
                        ((i1->ops[1].u.preg == hi0 && is_lo(i1->ops[2].u.preg)) ||
                         (i1->ops[2].u.preg == hi0 && is_lo(i1->ops[1].u.preg))) &&
                        (live_after[j + 1u] & reg_bit(hi0)) == 0u) {
                        matched_bit_sel = true;
                        mask = m;
                        d = i1->ops[0].u.preg;
                        src = (i1->ops[1].u.preg == hi0) ? i1->ops[2].u.preg : i1->ops[1].u.preg;
                        li_idx = j + 2u;
                    }
                }
                /* 4b: 4-insn ANDI + LI + LI + SELECT */
                if (!matched_bit_sel && j + 3u < ninst && ins->op == MI_T2_ANDI &&
                    is_lo(ins->ops[0].u.preg) && is_lo(ins->ops[1].u.preg) &&
                    !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                    uint32_t m = (uint32_t)ins->ops[2].u.imm;
                    if (m != 0u && (m & (m - 1u)) == 0u) {
                        matched_bit_sel = true;
                        mask = m;
                        d = ins->ops[0].u.preg;
                        src = ins->ops[1].u.preg;
                        li_idx = j + 1u;
                    }
                }
                if (matched_bit_sel && li_idx + 2u < ninst) {
                    const MInst *i2 = &blk->insts.data[li_idx];
                    const MInst *i3 = &blk->insts.data[li_idx + 1u];
                    const MInst *i4 = &blk->insts.data[li_idx + 2u];
                    bool sel_ok = false;
                    MPReg tv = MREG_NONE, fv = MREG_NONE;
                    if (i2->op == MI_T2_LI && i3->op == MI_T2_LI) {
                        if (i4->op == MI_T2_SELECT && i4->ops[0].u.preg == d && i4->ops[1].u.preg == d) {
                            sel_ok = true;
                            tv = i4->ops[2].u.preg;
                            fv = i4->ops[3].u.preg;
                        } else if (i4->op == MI_T2_CMP_SELECT && i4->ops[0].u.preg == d &&
                                   i4->ops[1].u.preg == d && i4->ops[2].kind == MOP_IMM &&
                                   i4->ops[2].u.imm == 0 &&
                                   ((MCond)i4->aux_id == MCOND_NE || (MCond)i4->aux_id == MCOND_EQ)) {
                            sel_ok = true;
                            if ((MCond)i4->aux_id == MCOND_NE) {
                                tv = i4->ops[3].u.preg;
                                fv = i4->ops[4].u.preg;
                            } else {
                                tv = i4->ops[4].u.preg;
                                fv = i4->ops[3].u.preg;
                            }
                        }
                    }
                    if (sel_ok) {
                        MPReg r2 = i2->ops[0].u.preg, r3 = i3->ops[0].u.preg;
                        if (r2 != r3 && r2 != d && r3 != d &&
                            ((tv == r2 && fv == r3) || (tv == r3 && fv == r2)) &&
                            (live_after[li_idx + 2u] & (reg_bit(r2) | reg_bit(r3))) == 0u) {
                            uint32_t tv_imm = (tv == r2) ? (uint32_t)i2->ops[1].u.imm : (uint32_t)i3->ops[1].u.imm;
                            uint32_t fv_imm = (fv == r2) ? (uint32_t)i2->ops[1].u.imm : (uint32_t)i3->ops[1].u.imm;
                            uint32_t bit = 0u, v = mask;
                            while ((v & 1u) == 0u) { v >>= 1u; bit++; }
                            uint32_t la_end = live_after[li_idx + 2u];
                            ctx->cur_live_after = la_end;
                            inv_cache(ctx);
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            uint32_t sh = 31u - bit;
                            bool np = false;
                            MPReg ts = pick_scratch_lo_with_live(ctx, reg_bit(d) | reg_bit(src), la_end, &np);
                            if (fv_imm == 0u && tv_imm <= 255u && !np) {
                                if (sh > 0u) {
                                    fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(d), gp_name(src), sh);
                                    note_bytes(ctx, 2u);
                                } else if (d != src) {
                                    fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(src));
                                    note_bytes(ctx, 2u);
                                }
                                fprintf(out, "\tasrs %s, %s, #31\n", gp_name(d), gp_name(d));
                                fprintf(out, "\tmovs %s, #%u\n", gp_name(ts), (unsigned)tv_imm);
                                fprintf(out, "\tands %s, %s\n", gp_name(d), gp_name(ts));
                                note_bytes(ctx, 6u);
                                set_z_flag(ctx, d, true);
                            } else {
                                uint32_t seq = ctx->local_lbl_seq++;
                                if (sh > 0u) {
                                    fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(d), gp_name(src), sh);
                                    note_bytes(ctx, 2u);
                                } else {
                                    fprintf(out, "\tcmp %s, #0\n", gp_name(src));
                                    note_bytes(ctx, 2u);
                                }
                                fprintf(out, "\tbpl %sself_%u\n", lp, seq);
                                emit_li32_lo(ctx, d, tv_imm);
                                fprintf(out, "\tb %ssele_%u\n", lp, seq);
                                fprintf(out, "%sself_%u:\n", lp, seq);
                                emit_li32_lo(ctx, d, fv_imm);
                                fprintf(out, "%ssele_%u:\n", lp, seq);
                                note_bytes(ctx, 4u);
                                inv_flags(ctx);
                            }
                            for (uint32_t sk = j + 1u; sk <= li_idx + 2u; ++sk) skip[sk] = 1u;
                            continue;
                        }
                    }
                }
                /* 4c: 3-insn LI r2, imm2; LI r3, imm3; SELECT d_lo, c, tv, fv */
                if (!skip[j + 1u] && !skip[j + 2u] && ins->op == MI_T2_LI &&
                    blk->insts.data[j + 1u].op == MI_T2_LI &&
                    blk->insts.data[j + 2u].op == MI_T2_SELECT) {
                    const MInst *i2 = &blk->insts.data[j + 1u];
                    const MInst *i3 = &blk->insts.data[j + 2u];
                    MPReg r1 = ins->ops[0].u.preg, r2 = i2->ops[0].u.preg;
                    MPReg sd = i3->ops[0].u.preg, sc = i3->ops[1].u.preg;
                    MPReg tv = i3->ops[2].u.preg, fv = i3->ops[3].u.preg;
                    if (is_lo(sd) && is_lo(sc) && r1 != r2 && r1 != sd && r2 != sd &&
                        r1 != sc && r2 != sc &&
                        ((tv == r1 && fv == r2) || (tv == r2 && fv == r1)) &&
                        (live_after[j + 2u] & (reg_bit(r1) | reg_bit(r2))) == 0u) {
                        uint32_t tv_imm = (tv == r1) ? (uint32_t)ins->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                        uint32_t fv_imm = (fv == r1) ? (uint32_t)ins->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                        uint32_t seq = ctx->local_lbl_seq++;
                        ctx->cur_live_after = live_after[j + 2u];
                        inv_cache(ctx);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        if (sc != ctx->last_z_reg) {
                            fprintf(out, "\tcmp %s, #0\n", gp_name(sc));
                            note_bytes(ctx, 2u);
                        }
                        fprintf(out, "\tbeq %sself_%u\n", lp, seq);
                        emit_li32_lo(ctx, sd, tv_imm);
                        fprintf(out, "\tb %ssele_%u\n", lp, seq);
                        fprintf(out, "%sself_%u:\n", lp, seq);
                        emit_li32_lo(ctx, sd, fv_imm);
                        fprintf(out, "%ssele_%u:\n", lp, seq);
                        note_bytes(ctx, 4u);
                        inv_flags(ctx);
                        skip[j + 1u] = skip[j + 2u] = 1u;
                        continue;
                    }
                }
                /* 4d: 3-insn LI r1, imm1; LI r2, imm2; CMP_SELECT d_lo, a, rhs, cc, tv, fv */
                if (!skip[j + 1u] && !skip[j + 2u] && ins->op == MI_T2_LI &&
                    blk->insts.data[j + 1u].op == MI_T2_LI &&
                    blk->insts.data[j + 2u].op == MI_T2_CMP_SELECT) {
                    const MInst *i2 = &blk->insts.data[j + 1u];
                    const MInst *i3 = &blk->insts.data[j + 2u];
                    MPReg r1 = ins->ops[0].u.preg, r2 = i2->ops[0].u.preg;
                    MPReg sd = i3->ops[0].u.preg, sa = i3->ops[1].u.preg;
                    MPReg tv = i3->ops[3].u.preg, fv = i3->ops[4].u.preg;
                    bool rhs_ok = (i3->ops[2].kind != MOP_PREG) ||
                                  (i3->ops[2].u.preg != r1 && i3->ops[2].u.preg != r2);
                    if (is_lo(sd) && r1 != r2 && r1 != sa && r2 != sa && rhs_ok &&
                        ((tv == r1 && fv == r2) || (tv == r2 && fv == r1)) &&
                        ((live_after[j + 2u] & ~reg_bit(sd)) & (reg_bit(r1) | reg_bit(r2))) == 0u) {
                        uint32_t tv_imm = (tv == r1) ? (uint32_t)ins->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                        uint32_t fv_imm = (fv == r1) ? (uint32_t)ins->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                        MCond cc = (MCond)i3->aux_id;
                        uint32_t la_end = live_after[j + 2u];
                        ctx->cur_live_after = la_end;
                        inv_cache(ctx);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        if (i3->aux_id2 == 1u && i3->ops[2].kind == MOP_IMM && is_lo(sa) &&
                            (cc == MCOND_EQ || cc == MCOND_NE)) {
                            uint32_t m = (uint32_t)i3->ops[2].u.imm;
                            if (m != 0u && (m & (m - 1u)) == 0u) {
                                if (cc == MCOND_EQ) {
                                    uint32_t tmp_imm = tv_imm; tv_imm = fv_imm; fv_imm = tmp_imm;
                                }
                                uint32_t bit = 0u, v = m;
                                while ((v & 1u) == 0u) { v >>= 1u; bit++; }
                                uint32_t sh = 31u - bit;
                                bool np = false;
                                MPReg ts = pick_scratch_lo_with_live(ctx, reg_bit(sd) | reg_bit(sa), la_end, &np);
                                if (fv_imm == 0u && tv_imm <= 255u && !np) {
                                    if (sh > 0u) {
                                        fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(sd), gp_name(sa), sh);
                                        note_bytes(ctx, 2u);
                                    } else if (sd != sa) {
                                        fprintf(out, "\tmov %s, %s\n", gp_name(sd), gp_name(sa));
                                        note_bytes(ctx, 2u);
                                    }
                                    fprintf(out, "\tasrs %s, %s, #31\n", gp_name(sd), gp_name(sd));
                                    fprintf(out, "\tmovs %s, #%u\n", gp_name(ts), (unsigned)tv_imm);
                                    fprintf(out, "\tands %s, %s\n", gp_name(sd), gp_name(ts));
                                    note_bytes(ctx, 6u);
                                    set_z_flag(ctx, sd, true);
                                } else {
                                    uint32_t seq = ctx->local_lbl_seq++;
                                    if (sh > 0u) {
                                        fprintf(out, "\tlsls %s, %s, #%u\n", gp_name(sd), gp_name(sa), sh);
                                        note_bytes(ctx, 2u);
                                    } else {
                                        fprintf(out, "\tcmp %s, #0\n", gp_name(sa));
                                        note_bytes(ctx, 2u);
                                    }
                                    fprintf(out, "\tbpl %sself_%u\n", lp, seq);
                                    emit_li32_lo(ctx, sd, tv_imm);
                                    fprintf(out, "\tb %ssele_%u\n", lp, seq);
                                    fprintf(out, "%sself_%u:\n", lp, seq);
                                    emit_li32_lo(ctx, sd, fv_imm);
                                    fprintf(out, "%ssele_%u:\n", lp, seq);
                                    note_bytes(ctx, 4u);
                                    inv_flags(ctx);
                                }
                                skip[j + 1u] = skip[j + 2u] = 1u;
                                continue;
                            }
                        }
                        uint32_t seq = ctx->local_lbl_seq++;
                        if (i3->aux_id2 == 1u) {
                            emit_t1_tst_op(ctx, sa, &i3->ops[2], reg_bit(sd), &cc);
                        } else if (i3->ops[2].kind == MOP_IMM) {
                            emit_t1_cmp_imm(ctx, sa, (uint32_t)i3->ops[2].u.imm, reg_bit(sd));
                        } else {
                            fprintf(out, "\tcmp %s, %s\n", gp_name(sa), gp_name(i3->ops[2].u.preg));
                            note_bytes(ctx, 2u);
                        }
                        MCond inv = pir_asm_invert_cond(cc);
                        fprintf(out, "\tb%s %sself_%u\n", pir_asm_arm32_cond_str(inv), lp, seq);
                        emit_li32_lo(ctx, sd, tv_imm);
                        fprintf(out, "\tb %ssele_%u\n", lp, seq);
                        fprintf(out, "%sself_%u:\n", lp, seq);
                        emit_li32_lo(ctx, sd, fv_imm);
                        fprintf(out, "%ssele_%u:\n", lp, seq);
                        note_bytes(ctx, 4u);
                        inv_flags(ctx);
                        skip[j + 1u] = skip[j + 2u] = 1u;
                        continue;
                    }
                }
            }

            /* 5. Predicated conditional ALU over SELECT / CMP_SELECT (e.g. crc16_ccitt:
             *    `eors r1, r4, r3; [cmp_]select r4, r0, [#0], r1, r4` where r1 dead after select
             *    ==> `cmp r0, #0; beq skip; eors r4, r3; skip:`). */
            if (j + 1u < ninst && !skip[j + 1u] &&
                (blk->insts.data[j + 1u].op == MI_T2_SELECT ||
                 blk->insts.data[j + 1u].op == MI_T2_CMP_SELECT)) {
                const MInst *sel = &blk->insts.data[j + 1u];
                bool is_csel = (sel->op == MI_T2_CMP_SELECT);
                MPReg d  = sel->ops[0].u.preg;
                MPReg c  = sel->ops[1].u.preg;
                MPReg tv = is_csel ? sel->ops[3].u.preg : sel->ops[2].u.preg;
                MPReg fv = is_csel ? sel->ops[4].u.preg : sel->ops[3].u.preg;
                if ((ins->op == MI_T2_XOR || ins->op == MI_T2_OR || ins->op == MI_T2_AND ||
                     ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) &&
                    ins->aux_id == 0u && ins->op_count == 3u &&
                    ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                    is_lo(ins->ops[0].u.preg) && is_lo(ins->ops[1].u.preg) && is_lo(ins->ops[2].u.preg) &&
                    is_lo(d) && is_lo(c) &&
                    ins->ops[0].u.preg != d && ins->ops[0].u.preg != c &&
                    (!is_csel || sel->ops[2].kind == MOP_IMM || ins->ops[0].u.preg != sel->ops[2].u.preg) &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u &&
                    ((d == fv && tv == ins->ops[0].u.preg) || (d == tv && fv == ins->ops[0].u.preg))) {
                    MPReg a = ins->ops[1].u.preg, b2 = ins->ops[2].u.preg;
                    bool is_bic = (ins->op == MI_T2_AND && ins->aux_lane2 == 1u);
                    bool comm = (ins->op != MI_T2_SUB && !is_bic);
                    if (a == d || (comm && b2 == d)) {
                        MPReg other = (a == d) ? b2 : a;
                        const char *mn = (ins->op == MI_T2_XOR) ? "eors"
                                       : (ins->op == MI_T2_OR)  ? "orrs"
                                       : is_bic                 ? "bics"
                                       : (ins->op == MI_T2_AND) ? "ands"
                                       : (ins->op == MI_T2_ADD) ? "adds" : "subs";
                        MCond cc = is_csel ? (MCond)sel->aux_id : MCOND_NE;
                        uint32_t seq = ctx->local_lbl_seq++;
                        ctx->cur_live_after = live_after[j + 1u];
                        inv_cache(ctx);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        if (is_csel) {
                            if (sel->aux_id2 == 1u) {
                                emit_t1_tst_op(ctx, c, &sel->ops[2], reg_bit(d) | reg_bit(other), &cc);
                            } else if (sel->ops[2].kind == MOP_IMM) {
                                uint32_t cim = (uint32_t)sel->ops[2].u.imm;
                                if (!(cim == 0u && c == ctx->last_z_reg && (cc == MCOND_EQ || cc == MCOND_NE))) {
                                    emit_t1_cmp_imm(ctx, c, cim, reg_bit(d) | reg_bit(other));
                                }
                            } else {
                                fprintf(out, "\tcmp %s, %s\n", gp_name(c), gp_name(sel->ops[2].u.preg));
                                note_bytes(ctx, 2u);
                            }
                        } else if (c != ctx->last_z_reg) {
                            fprintf(out, "\tcmp %s, #0\n", gp_name(c));
                            note_bytes(ctx, 2u);
                        }
                        MCond skip_cc = (d == fv) ? pir_asm_invert_cond(cc) : cc;
                        fprintf(out, "\tb%s %ssele_%u\n", pir_asm_arm32_cond_str(skip_cc), lp, seq);
                        if (ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) {
                            fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(d), gp_name(other));
                        } else {
                            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(other));
                        }
                        fprintf(out, "%ssele_%u:\n", lp, seq);
                        note_bytes(ctx, 4u);
                        inv_flags(ctx);
                        skip[j + 1u] = 1u;
                        continue;
                    }
                }
            }

            /* 6. High-reg (`r10..r12`) Producer -> Consumer Fusion! */
            if (j + 1u < ninst && !skip[j + 1u]) {
                const MInst *nxt = &blk->insts.data[j + 1u];

                /* 6a. `MI_T2_MOV hi, lo` + `MI_T2_ST hi, [base, disp]` (hi dead after store)
                 *     ==> `emit_store(lo, base, disp)`! */
                if (ins->op == MI_T2_MOV && !is_lo(ins->ops[0].u.preg) && is_lo(ins->ops[1].u.preg) &&
                    nxt->op == MI_T2_ST && nxt->ops[0].u.preg == ins->ops[0].u.preg &&
                    nxt->ops[1].u.preg != ins->ops[0].u.preg &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u) {
                    ctx->cur_live_after = live_after[j + 1u];
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, nxt->loc_idx);
                    emit_store(ctx, ins->ops[1].u.preg, nxt->ops[1].u.preg, nxt->ops[2].u.imm, nxt->width);
                    skip[j + 1u] = 1u;
                    continue;
                }

                /* 6b. `OP hi, ...` + `MI_T2_ST hi, [base, disp]` (hi dead after store)
                 *     ==> compute directly into dead low reg `t` (or single-push `t`), then `emit_store(t, ...)`! */
                if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
                    !is_lo(ins->ops[0].u.preg) &&
                    nxt->op == MI_T2_ST && nxt->ops[0].u.preg == ins->ops[0].u.preg &&
                    nxt->ops[1].u.preg != ins->ops[0].u.preg &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u &&
                    !((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 8u) &&
                    t1_can_subst_hi_def(ins, ins->ops[0].u.preg)) {
                    MPReg hi = ins->ops[0].u.preg;
                    uint32_t dead_avoid = live_after[j] | live_after[j + 1u] | t1_inst_all_regs(nxt);
                    MPReg t = MREG_NONE;
                    bool np = true;
                    for (uint8_t k = 1u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind == MOP_PREG && is_clobberable_lo(ctx, ins->ops[k].u.preg) &&
                            (dead_avoid & reg_bit(ins->ops[k].u.preg)) == 0u) {
                            t = ins->ops[k].u.preg;
                            np = false;
                            break;
                        }
                    }
                    if (np) {
                        uint32_t avoid = t1_inst_all_regs(ins) | t1_inst_all_regs(nxt);
                        t = pick_scratch_lo_with_live(ctx, avoid, live_after[j + 1u], &np);
                    }
                    if (!np) {
                        MInst f_ins = t1_replace_reg(ins, hi, t, true, false);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        ctx->cur_live_after = live_after[j + 1u] | reg_bit(t) | t1_inst_all_regs(nxt);
                        emit_inst(ctx, mf, &f_ins);
                        ctx->cur_live_after = live_after[j + 1u];
                        emit_store(ctx, t, nxt->ops[1].u.preg, nxt->ops[2].u.imm, nxt->width);
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (nxt->width == 4u) {
                        /* Single-push fusion when producer inputs are all low and store is direct [sp, #0..1016]! */
                        MPReg sb = nxt->ops[1].u.preg;
                        int64_t sd = nxt->ops[2].u.imm;
                        rewrite_fp_to_sp(ctx, &sb, &sd, 4u);
                        bool ins_all_lo = true;
                        for (uint8_t k = 1u; k < ins->op_count; ++k) {
                            if (ins->ops[k].kind == MOP_PREG && !is_lo(ins->ops[k].u.preg)) {
                                ins_all_lo = false;
                                break;
                            }
                        }
                        bool ins_simple = (ins->op == MI_T2_SHLI || ins->op == MI_T2_LSRI ||
                                           ins->op == MI_T2_ASRI || ins->op == MI_T2_EXT ||
                                           ins->op == MI_T2_NEG  || ins->op == MI_T2_LI ||
                                           ins->op == MI_T2_ADD  || ins->op == MI_T2_SUB ||
                                           ins->op == MI_T2_MUL  || ins->op == MI_T2_AND ||
                                           ins->op == MI_T2_OR   || ins->op == MI_T2_XOR ||
                                           ins->op == MI_T2_LD_IDX);
                        if (ins_simple && ins_all_lo && sb == T2_SP && sd >= 0 && sd <= 1016 && (sd & 3) == 0) {
                            MInst f_ins = t1_replace_reg(ins, hi, t, true, false);
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            emit_push_mask(ctx, reg_bit(t));
                            ctx->cur_live_after = 0xFFFFu; /* do not touch other regs inside pushed pair */
                            emit_inst(ctx, mf, &f_ins);
                            fprintf(out, "\tstr %s, [sp, #%" PRId64 "]\n", gp_name(t), sd + 4);
                            note_bytes(ctx, 2u);
                            emit_pop_mask(ctx, reg_bit(t));
                            inv_flags(ctx);
                            skip[j + 1u] = 1u;
                            continue;
                        }
                    }
                }

                /* 6c. `LD/LI/SYM_ADDR hi, ...` + `MOV d_lo, hi`: load/materialize directly into d_lo
                 *     (eliding `mov hi, rX` completely when hi is dead, or emitting a single `mov hi, d_lo`
                 *      without a scratch/push when hi remains live)! */
                if ((ins->op == MI_T2_LD || ins->op == MI_T2_LI || ins->op == MI_T2_SYM_ADDR) &&
                    !is_lo(ins->ops[0].u.preg) &&
                    nxt->op == MI_T2_MOV && is_lo(nxt->ops[0].u.preg) &&
                    (!ctx->has_fixed_fp || nxt->ops[0].u.preg != T2_FP_REG) &&
                    nxt->ops[1].u.preg == ins->ops[0].u.preg) {
                    MPReg hi = ins->ops[0].u.preg;
                    MPReg lo_dst = nxt->ops[0].u.preg;
                    bool hi_live = (live_after[j + 1u] & reg_bit(hi)) != 0u;
                    if (!hi_live || t1_is_hi_gp(hi)) {
                        MInst f_ins = t1_replace_reg(ins, hi, lo_dst, true, false);
                        ctx->cur_live_after = hi_live ? (live_after[j + 1u] | reg_bit(lo_dst))
                                                      : live_after[j + 1u];
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        emit_inst(ctx, mf, &f_ins);
                        inv_cache_reg(ctx, hi);
                        if (hi_live) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(hi), gp_name(lo_dst));
                            note_bytes(ctx, 2u);
                            set_hi_alias(ctx, hi, lo_dst);
                        }
                        skip[j + 1u] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }

                /* 6d. `MI_T2_LD hi, [base, disp]` or `MI_T2_LI hi, imm` + consumer `nxt` using `hi`
                 *     (and `hi` dead after `nxt`): load/materialize directly into low reg `t`
                 *     (reusing `nxt`'s low dest if non-conflicting, else a dead low reg `t`,
                 *      or single-push `t` for simple [sp] reload + low-reg op)! */
                if ((ins->op == MI_T2_LD || ins->op == MI_T2_LI || ins->op == MI_T2_SYM_ADDR) &&
                    !is_lo(ins->ops[0].u.preg) &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u &&
                    !((nxt->op == MI_T2_ADD || nxt->op == MI_T2_SUB) && nxt->aux_id == 8u) &&
                    t1_can_subst_hi_use(nxt, ins->ops[0].u.preg)) {
                    MPReg hi = ins->ops[0].u.preg;
                    /* Special case: `LI hi, imm` + `TST_BR lhs, hi, cc, tgt` -> fold imm into TST_BR! */
                    if (ins->op == MI_T2_LI && nxt->op == MI_T2_TST_BR &&
                        nxt->ops[1].kind == MOP_PREG && nxt->ops[1].u.preg == hi &&
                        nxt->ops[0].u.preg != hi) {
                        MInst f_nxt = *nxt;
                        f_nxt.ops[1] = mop_imm(ins->ops[1].u.imm);
                        work[j + 1u] = f_nxt;
                        inv_cache_reg(ctx, hi);
                        continue;
                    }
                    /* Special case: `LI hi, imm` + `AND/OR/XOR d, a, hi` -> `ANDI/ORI/XORI d, a, imm`! */
                    if (ins->op == MI_T2_LI &&
                        ((nxt->op == MI_T2_AND && nxt->aux_lane2 == 0u) ||
                         nxt->op == MI_T2_OR || nxt->op == MI_T2_XOR) &&
                        nxt->ops[1].u.preg != nxt->ops[2].u.preg) {
                        MPReg other = (nxt->ops[1].u.preg == hi) ? nxt->ops[2].u.preg : nxt->ops[1].u.preg;
                        MOpcode iop = (nxt->op == MI_T2_AND) ? MI_T2_ANDI
                                    : (nxt->op == MI_T2_OR)  ? MI_T2_ORI : MI_T2_XORI;
                        MInst f_nxt = minst_make_3(iop, nxt->width, nxt->loc_idx,
                                                   nxt->ops[0], mop_preg_use(other), ins->ops[1]);
                        ctx->cur_live_after = live_after[j + 1u];
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, nxt->loc_idx);
                        emit_inst(ctx, mf, &f_nxt);
                        skip[j + 1u] = 1u;
                        continue;
                    }

                    /* Choose low reg `t`: reuse `nxt`'s pure-def low dest if it doesn't collide with nxt's inputs! */
                    MPReg t = MREG_NONE;
                    bool np = false;
                    if (nxt->op_count >= 1u && nxt->ops[0].kind == MOP_PREG &&
                        nxt->ops[0].is_def && !nxt->ops[0].is_use && is_lo(nxt->ops[0].u.preg)) {
                        MPReg cand = nxt->ops[0].u.preg;
                        bool collides = false;
                        for (uint8_t k = 1u; k < nxt->op_count; ++k) {
                            if (nxt->ops[k].kind == MOP_PREG && nxt->ops[k].u.preg == cand) {
                                collides = true;
                                break;
                            }
                        }
                        if (!collides) t = cand;
                    }
                    if (t == MREG_NONE && ins->op == MI_T2_LD &&
                        ins->ops[1].kind == MOP_PREG && is_clobberable_lo(ctx, ins->ops[1].u.preg) &&
                        ((t1_inst_all_regs(nxt) | live_after[j + 1u]) & reg_bit(ins->ops[1].u.preg)) == 0u) {
                        t = ins->ops[1].u.preg;
                    }
                    if (t == MREG_NONE) {
                        uint32_t avoid = t1_inst_all_regs(ins) | t1_inst_all_regs(nxt);
                        MPReg cand = pick_scratch_lo_with_live(ctx, avoid, live_after[j + 1u], &np);
                        if (!np) t = cand;
                    }
                    if (t != MREG_NONE) {
                        MInst f_ins = t1_replace_reg(ins, hi, t, true, false);
                        MInst f_nxt = t1_replace_reg(nxt, hi, t, false, true);
                        uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        ctx->cur_live_after = live_after[j + 1u] | reg_bit(t) | t1_inst_all_regs(&f_nxt);
                        emit_inst(ctx, mf, &f_ins);
                        t1_apply_range_after(ctx, &f_ins, pre_u8, pre_u16, pre_nz);
                        inv_cache_reg(ctx, hi);
                        uint8_t btgt = 0u;
                        if (arm_is_cond_br(f_nxt.op, &btgt)) {
                            work[j + 1u] = f_nxt;
                            maybe_flush_ltorg(ctx, false);
                            continue;
                        }
                        ctx->cur_live_after = live_after[j + 1u];
                        uint16_t p2_u8 = ctx->val_u8, p2_u16 = ctx->val_u16, p2_nz = ctx->val_nz;
                        emit_inst(ctx, mf, &f_nxt);
                        t1_apply_range_after(ctx, &f_nxt, p2_u8, p2_u16, p2_nz);
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (ins->op == MI_T2_LI && (uint32_t)ins->ops[1].u.imm <= 255u &&
                               (nxt->op == MI_T2_SHL || (nxt->op == MI_T2_LSR && nxt->aux_id == 0u) ||
                                nxt->op == MI_T2_ASR) &&
                               nxt->op_count == 3u &&
                               is_lo(nxt->ops[0].u.preg) &&
                               nxt->ops[1].u.preg == hi &&
                               nxt->ops[2].u.preg == nxt->ops[0].u.preg) {
                        /* Single-push fusion: `LI hi, #imm8` + `SHL/LSR/ASR d_lo, hi, d_lo`! */
                        MPReg dl = nxt->ops[0].u.preg;
                        uint32_t avoid = reg_bit(dl);
                        bool np2 = false;
                        MPReg pt = pick_scratch_lo_with_live(ctx, avoid, live_after[j + 1u], &np2);
                        const char *mn = (nxt->op == MI_T2_SHL) ? "lsls"
                                       : (nxt->op == MI_T2_LSR) ? "lsrs" : "asrs";
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        if (np2) emit_push_mask(ctx, reg_bit(pt));
                        else inv_cache_reg(ctx, pt);
                        fprintf(out, "\tmovs %s, #%u\n\t%s %s, %s\n\tmov %s, %s\n",
                                gp_name(pt), (unsigned)(uint32_t)ins->ops[1].u.imm,
                                mn, gp_name(pt), gp_name(dl),
                                gp_name(dl), gp_name(pt));
                        note_bytes(ctx, 6u);
                        inv_cache_reg(ctx, dl);
                        if (np2) emit_pop_mask(ctx, reg_bit(pt));
                        inv_flags(ctx);
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (ins->op == MI_T2_LD && ins->width == 4u) {
                        /* Single-push fusion: `LD hi, [sp, #d]` + simple all-low `nxt(..., hi)`! */
                        MPReg lb = ins->ops[1].u.preg;
                        int64_t ld = ins->ops[2].u.imm;
                        rewrite_fp_to_sp(ctx, &lb, &ld, 4u);
                        bool nxt_other_lo = true;
                        for (uint8_t k = 0u; k < nxt->op_count; ++k) {
                            if (nxt->ops[k].kind == MOP_PREG && nxt->ops[k].u.preg != hi &&
                                (!is_lo(nxt->ops[k].u.preg) ||
                                 (ctx->has_fixed_fp && nxt->ops[k].u.preg == T2_FP_REG))) {
                                nxt_other_lo = false;
                                break;
                            }
                        }
                        bool nxt_simple = (nxt->op == MI_T2_ADD || nxt->op == MI_T2_SUB ||
                                           nxt->op == MI_T2_MUL || nxt->op == MI_T2_AND ||
                                           nxt->op == MI_T2_OR  || nxt->op == MI_T2_XOR ||
                                           nxt->op == MI_T2_SHL || nxt->op == MI_T2_LSR ||
                                           nxt->op == MI_T2_ASR || nxt->op == MI_T2_NEG ||
                                           nxt->op == MI_T2_ST_IDX || nxt->op == MI_T2_LD_IDX ||
                                           nxt->op == MI_T2_SHLI || nxt->op == MI_T2_LSRI ||
                                           nxt->op == MI_T2_ASRI || nxt->op == MI_T2_EXT ||
                                           (nxt->op == MI_T2_ADDI && nxt->ops[1].kind == MOP_PREG &&
                                            nxt->ops[1].u.preg == hi) ||
                                           (nxt->op == MI_T2_LD && nxt->ops[1].kind == MOP_PREG &&
                                            nxt->ops[1].u.preg == hi) ||
                                           (nxt->op == MI_T2_ST && nxt->ops[1].kind == MOP_PREG &&
                                            (nxt->ops[1].u.preg == hi || nxt->ops[0].u.preg == hi)));
                        if (nxt_simple && nxt_other_lo && lb == T2_SP && ld >= 0 && ld <= 1016 && (ld & 3) == 0) {
                            uint32_t avoid = t1_inst_all_regs(ins) | t1_inst_all_regs(nxt);
                            bool np2 = false;
                            MPReg pt = pick_scratch_lo_with_live(ctx, avoid, 0xFFFFu, &np2);
                            if ((avoid & reg_bit(pt)) == 0u) {
                                MInst f_nxt = t1_replace_reg(nxt, hi, pt, false, true);
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                emit_push_mask(ctx, reg_bit(pt));
                                fprintf(out, "\tldr %s, [sp, #%" PRId64 "]\n", gp_name(pt), ld + 4);
                                note_bytes(ctx, 2u);
                                ctx->cur_live_after = 0xFFFFu;
                                emit_inst(ctx, mf, &f_nxt);
                                emit_pop_mask(ctx, reg_bit(pt));
                                inv_flags(ctx);
                                skip[j + 1u] = 1u;
                                continue;
                            }
                        }
                    } else if ((ins->op == MI_T2_SYM_ADDR && !pir_arm_has_movw_movt(ctx->base.target)) ||
                               ins->op == MI_T2_LI) {
                        /* Single-push fusion: `SYM_ADDR/LI hi, ...` + simple all-low `nxt(..., hi)`! */
                        bool nxt_other_lo = true;
                        for (uint8_t k = 0u; k < nxt->op_count; ++k) {
                            if (nxt->ops[k].kind == MOP_PREG && nxt->ops[k].u.preg != hi &&
                                (!is_lo(nxt->ops[k].u.preg) ||
                                 (ctx->has_fixed_fp && nxt->ops[k].u.preg == T2_FP_REG))) {
                                nxt_other_lo = false;
                                break;
                            }
                        }
                        bool nxt_simple = (nxt->op == MI_T2_ADD || nxt->op == MI_T2_SUB ||
                                           nxt->op == MI_T2_MUL || nxt->op == MI_T2_AND ||
                                           nxt->op == MI_T2_OR  || nxt->op == MI_T2_XOR ||
                                           nxt->op == MI_T2_SHL || nxt->op == MI_T2_LSR ||
                                           nxt->op == MI_T2_ASR || nxt->op == MI_T2_NEG ||
                                           nxt->op == MI_T2_ST_IDX || nxt->op == MI_T2_LD_IDX ||
                                           nxt->op == MI_T2_SHLI || nxt->op == MI_T2_LSRI ||
                                           nxt->op == MI_T2_ASRI || nxt->op == MI_T2_EXT ||
                                           (nxt->op == MI_T2_ADDI && nxt->ops[1].kind == MOP_PREG &&
                                            nxt->ops[1].u.preg == hi) ||
                                           (nxt->op == MI_T2_LD && nxt->ops[1].kind == MOP_PREG &&
                                            nxt->ops[1].u.preg == hi) ||
                                           (nxt->op == MI_T2_ST && nxt->ops[1].kind == MOP_PREG &&
                                            (nxt->ops[1].u.preg == hi || nxt->ops[0].u.preg == hi)));
                        if (nxt_simple && nxt_other_lo) {
                            uint32_t avoid = t1_inst_all_regs(ins) | t1_inst_all_regs(nxt);
                            bool np2 = false;
                            MPReg pt = pick_scratch_lo_with_live(ctx, avoid, 0xFFFFu, &np2);
                            if ((avoid & reg_bit(pt)) == 0u) {
                                MInst f_ins = t1_replace_reg(ins, hi, pt, true, false);
                                MInst f_nxt = t1_replace_reg(nxt, hi, pt, false, true);
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                emit_push_mask(ctx, reg_bit(pt));
                                ctx->cur_live_after = 0xFFFFu;
                                emit_inst(ctx, mf, &f_ins);
                                emit_inst(ctx, mf, &f_nxt);
                                emit_pop_mask(ctx, reg_bit(pt));
                                inv_flags(ctx);
                                skip[j + 1u] = 1u;
                                maybe_flush_ltorg(ctx, false);
                                continue;
                            }
                        }
                    }
                }

                /* 6e. Live-hi single-push fusion: `SYM_ADDR hi, @sym` (when all low regs are live)
                 *     + 1..4 consecutive all-low `LD_IDX`/`ST_IDX` using `hi`! */
                if (ins->op == MI_T2_SYM_ADDR && !pir_arm_has_movw_movt(ctx->base.target) &&
                    !is_lo(ins->ops[0].u.preg) &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) != 0u &&
                    (nxt->op == MI_T2_LD_IDX || nxt->op == MI_T2_ST_IDX) &&
                    t1_can_subst_hi_use(nxt, ins->ops[0].u.preg)) {
                    MPReg hi = ins->ops[0].u.preg;
                    bool np_sym = false;
                    (void)pick_scratch_lo_with_live(ctx, reg_bit(hi), live_after[j], &np_sym);
                    bool nxt_other_lo = true;
                    for (uint8_t k = 0u; k < nxt->op_count; ++k) {
                        if (nxt->ops[k].kind == MOP_PREG && nxt->ops[k].u.preg != hi &&
                            !is_lo(nxt->ops[k].u.preg)) {
                            nxt_other_lo = false;
                            break;
                        }
                    }
                    if (np_sym && nxt_other_lo) {
                        uint32_t avoid = t1_inst_all_regs(ins) | t1_inst_all_regs(nxt);
                        bool np2 = false;
                        MPReg pt = pick_scratch_lo_with_live(ctx, avoid, 0xFFFFu, &np2);
                        uint32_t last_k = j + 1u;
                        for (uint32_t k = j + 2u; k < ninst && k <= j + 4u && !skip[k]; ++k) {
                            const MInst *cand = &blk->insts.data[k];
                            if ((cand->op != MI_T2_LD_IDX && cand->op != MI_T2_ST_IDX) ||
                                !t1_can_subst_hi_use(cand, hi) ||
                                (t1_inst_all_regs(cand) & reg_bit(pt)) != 0u) {
                                break;
                            }
                            bool cand_lo = true;
                            for (uint8_t opi = 0u; opi < cand->op_count; ++opi) {
                                if (cand->ops[opi].kind == MOP_PREG && cand->ops[opi].u.preg != hi &&
                                    !is_lo(cand->ops[opi].u.preg)) {
                                    cand_lo = false;
                                    break;
                                }
                            }
                            if (!cand_lo) break;
                            last_k = k;
                        }
                        MInst f_ins = t1_replace_reg(ins, hi, pt, true, false);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        emit_push_mask(ctx, reg_bit(pt));
                        ctx->cur_live_after = 0xFFFFu;
                        emit_inst(ctx, mf, &f_ins);
                        if ((live_after[last_k] & reg_bit(hi)) != 0u) {
                            fprintf(out, "\tmov %s, %s\n", gp_name(hi), gp_name(pt));
                            note_bytes(ctx, 2u);
                        }
                        for (uint32_t k = j + 1u; k <= last_k; ++k) {
                            MInst f_cand = t1_replace_reg(&blk->insts.data[k], hi, pt, false, true);
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, blk->insts.data[k].loc_idx);
                            emit_inst(ctx, mf, &f_cand);
                            skip[k] = 1u;
                        }
                        emit_pop_mask(ctx, reg_bit(pt));
                        inv_flags(ctx);
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }
                /* 6f. Secondary spill-reg RMW folding:
                 *     `MOV hi_tmp, hi_v` + `OP hi_tmp, hi_tmp, ...` + `MOV hi_v, hi_tmp`
                 *     (hi_tmp dead after j+2) ==> `OP hi_v, hi_v, ...`! */
                if (j + 2u < ninst && !skip[j + 2u] &&
                    ins->op == MI_T2_MOV && t1_is_hi_gp(ins->ops[0].u.preg) &&
                    t1_is_hi_gp(ins->ops[1].u.preg) && ins->ops[0].u.preg != ins->ops[1].u.preg) {
                    MPReg hi_tmp = ins->ops[0].u.preg;
                    MPReg hi_v   = ins->ops[1].u.preg;
                    const MInst *st_mv = &blk->insts.data[j + 2u];
                    if (st_mv->op == MI_T2_MOV &&
                        st_mv->ops[0].u.preg == hi_v && st_mv->ops[1].u.preg == hi_tmp &&
                        (live_after[j + 2u] & reg_bit(hi_tmp)) == 0u &&
                        t1_can_subst_hi_rmw(nxt, hi_tmp) &&
                        (t1_inst_all_regs(nxt) & reg_bit(hi_v)) == 0u) {
                        MInst f_mid = t1_replace_reg(nxt, hi_tmp, hi_v, true, true);
                        ctx->cur_live_after = live_after[j + 2u];
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, nxt->loc_idx);
                        emit_inst(ctx, mf, &f_mid);
                        skip[j + 1u] = skip[j + 2u] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }

                /* 6g. Secondary spill-reg reload forwarding (2-move and 1-move):
                 *     `MOV h1, s1; [MOV h2, s2;] OP(..., h1 [, h2])` (h1/h2 dead after OP)
                 *     ==> `OP(..., s1 [, s2])`! */
                if (ins->op == MI_T2_MOV && t1_is_hi_gp(ins->ops[0].u.preg) &&
                    t1_is_hi_gp(ins->ops[1].u.preg) && ins->ops[0].u.preg != ins->ops[1].u.preg) {
                    MPReg h1 = ins->ops[0].u.preg, s1 = ins->ops[1].u.preg;
                    if (j + 2u < ninst && !skip[j + 2u] &&
                        nxt->op == MI_T2_MOV && t1_is_hi_gp(nxt->ops[0].u.preg) &&
                        t1_is_hi_gp(nxt->ops[1].u.preg) && nxt->ops[0].u.preg != nxt->ops[1].u.preg) {
                        MPReg h2 = nxt->ops[0].u.preg, s2 = nxt->ops[1].u.preg;
                        const MInst *cons = &blk->insts.data[j + 2u];
                        if (h1 != h2 && s2 != h1 &&
                            (live_after[j + 2u] & (reg_bit(h1) | reg_bit(h2))) == 0u &&
                            !((cons->op == MI_T2_ADD || cons->op == MI_T2_SUB) && cons->aux_id == 8u) &&
                            t1_can_subst_hi_use(cons, h1) && t1_can_subst_hi_use(cons, h2) &&
                            (t1_inst_all_regs(cons) & (reg_bit(s1) | reg_bit(s2))) == 0u) {
                            MInst f_cons = t1_replace_reg(cons, h1, s1, false, true);
                            f_cons       = t1_replace_reg(&f_cons, h2, s2, false, true);
                            uint8_t btgt = 0u;
                            if (arm_is_cond_br(f_cons.op, &btgt)) {
                                work[j + 2u] = f_cons;
                                skip[j + 1u] = 1u;
                                inv_cache_reg(ctx, h1);
                                inv_cache_reg(ctx, h2);
                                continue;
                            }
                            uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
                            ctx->cur_live_after = live_after[j + 2u];
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, cons->loc_idx);
                            emit_inst(ctx, mf, &f_cons);
                            t1_apply_range_after(ctx, &f_cons, pre_u8, pre_u16, pre_nz);
                            inv_cache_reg(ctx, h1);
                            inv_cache_reg(ctx, h2);
                            skip[j + 1u] = skip[j + 2u] = 1u;
                            maybe_flush_ltorg(ctx, false);
                            continue;
                        }
                    }
                    if ((live_after[j + 1u] & reg_bit(h1)) == 0u &&
                        !((nxt->op == MI_T2_ADD || nxt->op == MI_T2_SUB) && nxt->aux_id == 8u) &&
                        t1_can_subst_hi_use(nxt, h1) &&
                        (t1_inst_all_regs(nxt) & reg_bit(s1)) == 0u) {
                        MInst f_nxt = t1_replace_reg(nxt, h1, s1, false, true);
                        uint8_t btgt = 0u;
                        if (arm_is_cond_br(f_nxt.op, &btgt)) {
                            work[j + 1u] = f_nxt;
                            inv_cache_reg(ctx, h1);
                            continue;
                        }
                        uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
                        ctx->cur_live_after = live_after[j + 1u];
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, nxt->loc_idx);
                        emit_inst(ctx, mf, &f_nxt);
                        t1_apply_range_after(ctx, &f_nxt, pre_u8, pre_u16, pre_nz);
                        inv_cache_reg(ctx, h1);
                        skip[j + 1u] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }

                /* 6h. Secondary spill-reg store forwarding:
                 *     `OP hi_tmp, ...` + `MOV hi_dst, hi_tmp` (hi_tmp dead after j+1)
                 *     ==> `OP hi_dst, ...`! */
                if (nxt->op == MI_T2_MOV && t1_is_hi_gp(nxt->ops[0].u.preg) &&
                    t1_is_hi_gp(nxt->ops[1].u.preg) && nxt->ops[0].u.preg != nxt->ops[1].u.preg) {
                    MPReg hi_dst = nxt->ops[0].u.preg;
                    MPReg hi_tmp = nxt->ops[1].u.preg;
                    if ((live_after[j + 1u] & reg_bit(hi_tmp)) == 0u &&
                        !((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 8u) &&
                        t1_can_subst_hi_def(ins, hi_tmp) &&
                        (t1_inst_all_regs(ins) & reg_bit(hi_dst)) == 0u) {
                        MInst f_ins = t1_replace_reg(ins, hi_tmp, hi_dst, true, false);
                        ctx->cur_live_after = live_after[j + 1u];
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        emit_inst(ctx, mf, &f_ins);
                        skip[j + 1u] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }

                /* 6i. Multi-consumer & RMW high-reg live-range promotion [j .. end_k]:
                 *     When `j` defines high reg `hi` (r8..r12, including RMW defs on `hi`) and
                 *     `hi` dies within the next <= 12 instructions in this block, promote `hi`
                 *     directly to a free low reg `t` in-place across `work[j .. end_k]` and update
                 *     `live_after[j .. end_k-1]`, so downstream instructions (including paired
                 *     `[sp]`/`[pc]` reloads into r11/r12) cascade through Rules 1..7 cleanly! */
                if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                    t1_is_hi_gp(ins->ops[0].u.preg) &&
                    (live_after[j] & reg_bit(ins->ops[0].u.preg)) != 0u &&
                    t1_can_subst_hi_def_any(ins, ins->ops[0].u.preg)) {
                    MPReg hi = ins->ops[0].u.preg;
                    uint32_t end_k = 0u;
                    bool found_span = false;
                    bool span_has_rmw = false;
                    uint32_t scan_lim = (j + 13u < ninst) ? (j + 13u) : ninst;
                    for (uint32_t k = j + 1u; k < scan_lim; ++k) {
                        if (skip[k] || blk->insts.data[k].op == MI_NOP) continue;
                        const MInst *ck = &blk->insts.data[k];
                        if (t1_inst_blocks_hi_span(ck)) break;
                        bool u_hi = false, d_hi = false;
                        for (uint8_t opi = 0u; opi < ck->op_count; ++opi) {
                            if (ck->ops[opi].kind == MOP_PREG && ck->ops[opi].u.preg == hi) {
                                if (ck->ops[opi].is_use) u_hi = true;
                                if (ck->ops[opi].is_def) d_hi = true;
                            }
                        }
                        if (d_hi && !u_hi) break;
                        if (d_hi && u_hi) {
                            if (!t1_can_subst_hi_rmw_ext(ck, hi)) break;
                            span_has_rmw = true;
                        } else if (u_hi) {
                            if (!t1_can_subst_hi_use_ext(ck, hi)) break;
                        }
                        uint8_t c_btgt = 0u;
                        bool is_cbr = arm_is_cond_br(ck->op, &c_btgt);
                        if ((live_after[k] & reg_bit(hi)) == 0u) {
                            end_k = k;
                            found_span = true;
                            break;
                        }
                        if (is_cbr) break;
                    }
                    if (found_span) {
                        MPReg t = MREG_NONE;
                        bool skip_j_mov = false;

                        /* Zero-copy case: `MOV hi, src_lo` with no RMW on `hi` and no def of `src_lo`
                         * before `end_k` -> simply use `src_lo` directly and skip `j`! */
                        if (ins->op == MI_T2_MOV && !span_has_rmw && is_lo(ins->ops[1].u.preg) &&
                            (!ctx->has_fixed_fp || ins->ops[1].u.preg != T2_FP_REG)) {
                            MPReg src_lo = ins->ops[1].u.preg;
                            bool src_clob = false;
                            for (uint32_t m = j + 1u; m < end_k; ++m) {
                                if (skip[m]) continue;
                                const MInst *cm = &blk->insts.data[m];
                                for (uint8_t opi = 0u; opi < cm->op_count; ++opi) {
                                    if (cm->ops[opi].kind == MOP_PREG && cm->ops[opi].is_def &&
                                        cm->ops[opi].u.preg == src_lo) {
                                        src_clob = true;
                                        break;
                                    }
                                }
                                if (src_clob) break;
                            }
                            if (!src_clob) {
                                t = src_lo;
                                skip_j_mov = true;
                            }
                        }

                        if (t == MREG_NONE) {
                            uint32_t span_live_mid = 0u;
                            uint32_t mid_regs = 0u;
                            for (uint32_t m = j; m < end_k; ++m) {
                                if (skip[m]) continue;
                                span_live_mid |= live_after[m];
                                if (m > j) mid_regs |= t1_inst_all_regs(&blk->insts.data[m]);
                            }
                            const MInst *ek = &blk->insts.data[end_k];

                            /* Priority 1: reuse `end_k`'s pure-def low dest if free across [j..end_k-1] */
                            if (ek->op_count >= 1u && ek->ops[0].kind == MOP_PREG &&
                                ek->ops[0].is_def && !ek->ops[0].is_use &&
                                is_clobberable_lo(ctx, ek->ops[0].u.preg)) {
                                MPReg cand = ek->ops[0].u.preg;
                                bool ok_cand = ((span_live_mid | mid_regs) & reg_bit(cand)) == 0u;
                                for (uint8_t opi = 1u; ok_cand && opi < ek->op_count; ++opi) {
                                    if (ek->ops[opi].kind == MOP_PREG && ek->ops[opi].u.preg == cand) {
                                        ok_cand = false;
                                    }
                                }
                                if (ok_cand) t = cand;
                            }

                            /* Priority 2: reuse a dead low input of `j` (saves mov in 2-op ALU!) */
                            uint32_t must_avoid = span_live_mid | mid_regs | live_after[end_k] |
                                                  t1_inst_all_regs(ek);
                            if (t == MREG_NONE) {
                                for (uint8_t opi = 1u; opi < ins->op_count; ++opi) {
                                    if (ins->ops[opi].kind == MOP_PREG &&
                                        is_clobberable_lo(ctx, ins->ops[opi].u.preg) &&
                                        (must_avoid & reg_bit(ins->ops[opi].u.preg)) == 0u) {
                                        t = ins->ops[opi].u.preg;
                                        break;
                                    }
                                }
                            }

                            /* Priority 3: any dead clobberable low scratch across [j..end_k] */
                            if (t == MREG_NONE) {
                                bool np = false;
                                MPReg cand = pick_scratch_lo_with_live(ctx, must_avoid, 0u, &np);
                                if (!np) t = cand;
                            }
                        }

                        if (t != MREG_NONE) {
                            for (uint32_t m = j; m < end_k; ++m) {
                                live_after[m] = (live_after[m] & ~reg_bit(hi)) | reg_bit(t);
                            }
                            for (uint32_t m = j + 1u; m <= end_k; ++m) {
                                if (skip[m] || work[m].op == MI_NOP) continue;
                                work[m] = t1_replace_reg(&work[m], hi, t, true, true);
                            }
                            if (skip_j_mov) {
                                work[j].op = MI_NOP;
                                skip[j]    = 1u;
                                inv_cache_reg(ctx, hi);
                                continue;
                            }
                            uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
                            work[j] = t1_replace_reg(&work[j], hi, t, true, false);
                            ctx->cur_live_after = live_after[j];
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, work[j].loc_idx);
                            emit_inst(ctx, mf, &work[j]);
                            t1_apply_range_after(ctx, &work[j], pre_u8, pre_u16, pre_nz);
                            inv_cache_reg(ctx, hi);
                            maybe_flush_ltorg(ctx, false);
                            continue;
                        }
                    }
                }
            }

            /* Always restore exact live_after[j] before falling through! */
            ctx->cur_live_after = live_after[j];

            /* 7. Conditional branch optimizations:
             *    - Phi-copy backedge trampoline elimination
             *    - Branch inversion (`b<cc> exit; b loop` -> `b<!cc> loop; [b exit]`)
             *    - Fallthrough elimination (`b<cc> next_live; b other` -> `b<!cc> other`) */
            uint8_t br_tgt_idx = 0u;
            if (arm_is_cond_br(ins->op, &br_tgt_idx)) {
                uint32_t nxt_idx = j + 1u;
                while (nxt_idx < ninst && skip[nxt_idx]) nxt_idx++;

                if (t1_try_emit_phi_backedge(ctx, mod, mf, blk, b, next_live, live_in,
                                             j, nxt_idx, skip, &loc_st)) {
                    continue;
                }

                if (nxt_idx < ninst && blk->insts.data[nxt_idx].op == MI_T2_B) {
                    uint32_t after_b = nxt_idx + 1u;
                    while (after_b < ninst && skip[after_b]) after_b++;
                    if (after_b == ninst) {
                        uint32_t t_true  = redir_blk(ctx, ins->ops[br_tgt_idx].u.block_id);
                        uint32_t t_false = redir_blk(ctx, blk->insts.data[nxt_idx].ops[0].u.block_id);
                        bool inv_fall = (t_true == next_live);
                        bool inv_back = (t_false <= b && (t_true > b || t_true < t_false) &&
                                         t1_can_b8_blk(ctx, t_false));
                        if (inv_fall || inv_back) {
                            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                            MCond cc = MCOND_EQ;
                            emit_cond_cmp(ctx, ins, &cc);
                            emit_cond_branch_blk(ctx, mf, pir_asm_invert_cond(cc), t_false);
                            if (t_true != next_live) {
                                emit_branch_blk(ctx, mf, t_true);
                            }
                            skip[nxt_idx] = 1u;
                            maybe_flush_ltorg(ctx, t_true != next_live);
                            continue;
                        }
                    }
                }
            }

            uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
            t1_apply_range_after(ctx, ins, pre_u8, pre_u16, pre_nz);
            maybe_flush_ltorg(ctx, false);
        }

        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
        if (work != work_buf) free(work);
    }

    if (ctx->lit_count > 0u) {
        fprintf(out, "\t.p2align 2\n\t.ltorg\n");
        ctx->lit_count     = 0u;
        ctx->lit_est_bytes = 0u;
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir      = NULL;
    ctx->blk_skip       = NULL;
    ctx->blk_off        = NULL;
    ctx->blk_size       = NULL;
    ctx->blk_in_loop    = NULL;
    ctx->actual_blk_est = NULL;
    free(blk_redir);
    free(blk_skip);
    free(blk_off);
    free(blk_size);
    free(blk_in_loop);
    free(actual_blk_est);
    free(live_in);
    free(u8_in);
    free(u16_in);
    free(nz_in);
    return true;
}

void pir_thumb1_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    T1AsmCtx *ctx = (T1AsmCtx *)calloc(1u, sizeof(T1AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, t1_emit_function);
    if (pir_arm_effective_isa(target) == PIR_ARM_ISA_V8M_BASE) {
        ctx->base.header_prefix = "@ Generated by pirc (ARMv8-M Baseline Thumb soft-float)\n\t.syntax unified\n\t.arch armv8-m.base\n\t.thumb\n";
    } else {
        ctx->base.header_prefix = "@ Generated by pirc (ARM Cortex-M0 / ARMv6-M Thumb-1 soft-float)\n\t.syntax unified\n\t.arch armv6-m\n\t.thumb\n";
    }
}

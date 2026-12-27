/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1, 16-bit ISA, soft-float) Direct ELF32
 * Machine-Code Encoder.
 *
 * Consumes MIR produced by pir_thumb2_isel_func + pir_regalloc_run (low regs r0..r6,
 * FP r7, spill scratches r10..r12) + pir_thumb2_frame_lower and emits pure ARMv6-M
 * Thumb-1 machine code directly into PirObj (ELF32 little-endian, SHT_REL).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/thumb1/thumb1_common.h"
#include "obj/obj.h"
#include "target/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ARM ELF32 SHT_REL relocation types (R_ARM_ABS32 = 2 is emitted via PIR_REL_ABS32) */
#define R_ARM_THM_CALL        10u
#define R_ARM_THM_MOVW_ABS_NC 47u
#define R_ARM_THM_MOVT_ABS    48u

typedef enum {
    T1_ALU_ADD = 0,
    T1_ALU_SUB,
    T1_ALU_AND,
    T1_ALU_EOR,
    T1_ALU_LSL,
    T1_ALU_LSR,
    T1_ALU_ASR,
    T1_ALU_ROR,
    T1_ALU_ORR,
    T1_ALU_BIC,
    T1_ALU_MUL,
} T1AluOp;

typedef enum {
    T1_LIT_CONST = 0, /* Raw 32-bit constant word */
    T1_LIT_SYM,       /* Global/external symbol + addend (R_ARM_ABS32) */
    T1_LIT_BLK,       /* Intra-function block address + 1 (Thumb bit) */
    T1_LIT_JT,        /* Intra-function jump-table address (even, 4-byte aligned) */
} T1LitKind;

typedef struct {
    T1LitKind kind;
    uint32_t  val;         /* T1_LIT_CONST */
    uint32_t  sym_idx;     /* T1_LIT_SYM */
    int64_t   addend;      /* T1_LIT_SYM */
    uint32_t  target_blk;  /* T1_LIT_BLK */
    uint64_t  emitted_pos; /* Populated when literal pool is flushed */
} T1LitEntry;

typedef struct {
    uint64_t ldr_pos;
    uint32_t rt;
    uint32_t ent_idx;
} T1LitRef;

typedef enum {
    T1_FIX_B8 = 0,   /* 16-bit conditional branch b<cc> (delta in [-256, +254]) */
    T1_FIX_B11,      /* 16-bit unconditional branch b (delta in [-2048, +2046]) */
    T1_FIX_B24,      /* 32-bit ARMv8-M Baseline unconditional branch b.w */
    T1_FIX_CBZ,      /* 16-bit ARMv8-M Baseline forward cbz/cbnz (delta in [0, +126]) */
    T1_FIX_WORD_BLK, /* 32-bit word -> fn_base_sym + (blk_off[target_b] - fn_start) + 1 */
    T1_FIX_WORD_OFF, /* 32-bit word -> fn_base_sym + addend */
} T1FixKind;

typedef struct {
    T1FixKind kind;
    uint32_t  sec_idx;
    uint64_t  pos;
    uint32_t  src_blk;
    uint32_t  target_b;
    int64_t   addend;
} T1Fixup;

typedef struct {
    PirObjBaseCtx        base;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint64_t             fn_start;
    const uint32_t      *blk_redir;
    bool                *blk_skip;
    const uint32_t      *blk_off;
    const uint32_t      *blk_size;
    const bool          *blk_in_loop;
    const uint64_t      *actual_blk_off;
    uint8_t             *blk_relax_b8;
    uint8_t             *blk_relax_b11;
    uint32_t             cur_blk;
    uint32_t             relax_level;    /* 0=selective/est, 1=relax all fwd B8, 2=relax all fwd B8+B11 */
    bool                 encode_err;
    uint32_t             saved_lo_mask;  /* bits 4..6 of callee-saved low regs pushed in prologue */
    uint32_t             cur_live_after; /* GP r0..r15 liveness mask immediately after current op */
    bool                 has_fixed_fp;   /* r7 == sp + local_frame_size across body */
    bool                 fp_sp_valid;    /* true when sp - r7 == cur_sp_from_fp */
    int64_t              cur_sp_from_fp; /* current (sp - r7), typically -local_frame_size */
    MPReg                last_z_reg;     /* low reg whose Z flag is valid in APSR, or MREG_NONE */
    bool                 last_nz_signed; /* true if N flag also reflects signedness (V unaffected) */
    uint8_t              hi_alias[16];   /* if < 8, low reg holding identical value to high reg r */
    uint32_t             lo_sym[8];      /* known symbol idx in low reg r (non-TLS/GOT), or UINT32_MAX */
    int64_t              lo_sym_off[8];  /* addend for lo_sym[r] */
    uint16_t             val_u8;         /* bit r=1 if r0..r15 provably in [0, 255] */
    uint16_t             val_u16;        /* bit r=1 if r0..r15 provably in [0, 65535] */
    uint16_t             val_nz;         /* bit r=1 if r0..r15 provably != 0 */

    /* Pending inline literal pool */
    T1LitEntry          *lit_ents;
    uint32_t             lit_ent_len;
    uint32_t             lit_ent_cap;
    T1LitRef            *lit_refs;
    uint32_t             lit_ref_len;
    uint32_t             lit_ref_cap;
    uint64_t             lit_first_pos;

    /* Function-level branch and word fixups */
    T1Fixup             *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} T1EncCtx;

/* =========================================================================
 * Register & Flag Helpers
 * ========================================================================= */

static uint32_t rnum(MPReg r) {
    return t2_reg_num(r) & 15u;
}

static bool is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static uint32_t reg_bit(MPReg r) {
    return (r < 16u) ? (1u << (t2_reg_num(r) & 15u)) : 0u;
}

static void inv_flags(T1EncCtx *ctx) {
    ctx->last_z_reg     = MREG_NONE;
    ctx->last_nz_signed = false;
}

static void inv_cache(T1EncCtx *ctx) {
    memset(ctx->hi_alias, 0xFF, sizeof(ctx->hi_alias));
    for (uint32_t i = 0u; i < 8u; ++i) {
        ctx->lo_sym[i] = UINT32_MAX;
    }
    ctx->val_u8  = 0u;
    ctx->val_u16 = 0u;
    ctx->val_nz  = 0u;
}

static void inv_cache_reg(T1EncCtx *ctx, MPReg r) {
    uint32_t rn = rnum(r);
    if (rn < 16u) {
        uint16_t bm = (uint16_t)(1u << rn);
        ctx->val_u8  &= (uint16_t)~bm;
        ctx->val_u16 &= (uint16_t)~bm;
        ctx->val_nz  &= (uint16_t)~bm;
    }
    if (rn < 8u) {
        ctx->lo_sym[rn] = UINT32_MAX;
        for (uint32_t h = 8u; h < 13u; ++h) {
            if (ctx->hi_alias[h] == rn) ctx->hi_alias[h] = 0xFFu;
        }
    } else if (rn < 16u) {
        ctx->hi_alias[rn] = 0xFFu;
    }
}

static void set_hi_alias(T1EncCtx *ctx, MPReg hi, MPReg lo) {
    uint32_t hn = rnum(hi);
    uint32_t ln = rnum(lo);
    if (hn >= 8u && hn < 13u && ln < 8u) {
        ctx->hi_alias[hn] = (uint8_t)ln;
    }
}

static MPReg resolve_hi_alias(const T1EncCtx *ctx, MPReg r) {
    uint32_t rn = rnum(r);
    if (rn >= 8u && rn < 13u && ctx->hi_alias[rn] < 8u) {
        return T2_GP(ctx->hi_alias[rn]);
    }
    return r;
}

static void set_z_flag(T1EncCtx *ctx, MPReg r, bool nz_signed) {
    if (is_lo(r)) {
        ctx->last_z_reg     = r;
        ctx->last_nz_signed = nz_signed;
    } else {
        inv_flags(ctx);
    }
}

static uint32_t redir_blk(const T1EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const T1EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

static void emit16(T1EncCtx *ctx, uint16_t hw) {
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw);
}

static void emit32_t1(T1EncCtx *ctx, uint16_t hw1, uint16_t hw2) {
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw1);
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw2);
}

/* =========================================================================
 * ARMv6-M Thumb-1 Instruction Encoders
 * ========================================================================= */

static uint32_t t1_cond_code(MCond c) {
    switch (c) {
        case MCOND_EQ: return 0x0u;
        case MCOND_NE: return 0x1u;
        case MCOND_CS: return 0x2u;
        case MCOND_CC: return 0x3u;
        case MCOND_MI: return 0x4u;
        case MCOND_PL: return 0x5u;
        case MCOND_VS: return 0x6u;
        case MCOND_VC: return 0x7u;
        case MCOND_HI: return 0x8u;
        case MCOND_LS: return 0x9u;
        case MCOND_GE: return 0xAu;
        case MCOND_LT: return 0xBu;
        case MCOND_GT: return 0xCu;
        case MCOND_LE: return 0xDu;
        case MCOND_P:  return 0x6u; /* VS */
        case MCOND_NP: return 0x7u; /* VC */
    }
    return 0x0u;
}

/* Moves & Immediates */
static uint16_t t1_movs_imm(uint32_t rd, uint32_t imm8) {
    return (uint16_t)(0x2000u | ((rd & 7u) << 8u) | (imm8 & 0xFFu));
}
static uint16_t t1_mov_any(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0x4600u | ((rd & 8u) << 4u) | ((rm & 15u) << 3u) | (rd & 7u));
}
static uint16_t t1_mvns(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0x43C0u | ((rm & 7u) << 3u) | (rd & 7u));
}

/* Add / Sub / Neg */
static uint16_t t1_adds_imm3(uint32_t rd, uint32_t rn, uint32_t imm3) {
    return (uint16_t)(0x1C00u | ((imm3 & 7u) << 6u) | ((rn & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_subs_imm3(uint32_t rd, uint32_t rn, uint32_t imm3) {
    return (uint16_t)(0x1E00u | ((imm3 & 7u) << 6u) | ((rn & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_adds_imm8(uint32_t rdn, uint32_t imm8) {
    return (uint16_t)(0x3000u | ((rdn & 7u) << 8u) | (imm8 & 0xFFu));
}
static uint16_t t1_subs_imm8(uint32_t rdn, uint32_t imm8) {
    return (uint16_t)(0x3800u | ((rdn & 7u) << 8u) | (imm8 & 0xFFu));
}
static uint16_t t1_adds_rrr(uint32_t rd, uint32_t rn, uint32_t rm) {
    return (uint16_t)(0x1800u | ((rm & 7u) << 6u) | ((rn & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_subs_rrr(uint32_t rd, uint32_t rn, uint32_t rm) {
    return (uint16_t)(0x1A00u | ((rm & 7u) << 6u) | ((rn & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_add_any(uint32_t rdn, uint32_t rm) {
    return (uint16_t)(0x4400u | ((rdn & 8u) << 4u) | ((rm & 15u) << 3u) | (rdn & 7u));
}
static uint16_t t1_add_sp_imm7(uint32_t imm) {
    return (uint16_t)(0xB000u | ((imm >> 2u) & 0x7Fu));
}
static uint16_t t1_sub_sp_imm7(uint32_t imm) {
    return (uint16_t)(0xB080u | ((imm >> 2u) & 0x7Fu));
}
static uint16_t t1_add_rd_sp_imm8(uint32_t rd, uint32_t imm) {
    return (uint16_t)(0xA800u | ((rd & 7u) << 8u) | ((imm >> 2u) & 0xFFu));
}
static uint16_t t1_rsbs_0(uint32_t rd, uint32_t rn) {
    return (uint16_t)(0x4240u | ((rn & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_adcs(uint32_t rdn, uint32_t rm) {
    return (uint16_t)(0x4140u | ((rm & 7u) << 3u) | (rdn & 7u));
}
static uint16_t t1_sbcs(uint32_t rdn, uint32_t rm) {
    return (uint16_t)(0x4180u | ((rm & 7u) << 3u) | (rdn & 7u));
}

/* 2-op Destructive ALU & Shifts */
static uint16_t t1_alu2(T1AluOp op, uint32_t rdn, uint32_t rm) {
    uint32_t base = 0x4000u;
    switch (op) {
        case T1_ALU_AND: base = 0x4000u; break;
        case T1_ALU_EOR: base = 0x4040u; break;
        case T1_ALU_LSL: base = 0x4080u; break;
        case T1_ALU_LSR: base = 0x40C0u; break;
        case T1_ALU_ASR: base = 0x4100u; break;
        case T1_ALU_ROR: base = 0x41C0u; break;
        case T1_ALU_ORR: base = 0x4300u; break;
        case T1_ALU_MUL: base = 0x4340u; break;
        case T1_ALU_BIC: base = 0x4380u; break;
        case T1_ALU_ADD:
        case T1_ALU_SUB: abort();
    }
    return (uint16_t)(base | ((rm & 7u) << 3u) | (rdn & 7u));
}
static uint16_t t1_lsls_imm(uint32_t rd, uint32_t rm, uint32_t imm5) {
    return (uint16_t)(0x0000u | ((imm5 & 31u) << 6u) | ((rm & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_lsrs_imm(uint32_t rd, uint32_t rm, uint32_t imm5) {
    return (uint16_t)(0x0800u | ((imm5 & 31u) << 6u) | ((rm & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_asrs_imm(uint32_t rd, uint32_t rm, uint32_t imm5) {
    return (uint16_t)(0x1000u | ((imm5 & 31u) << 6u) | ((rm & 7u) << 3u) | (rd & 7u));
}

/* Comparisons & Tests */
static uint16_t t1_cmp_imm(uint32_t rn, uint32_t imm8) {
    return (uint16_t)(0x2800u | ((rn & 7u) << 8u) | (imm8 & 0xFFu));
}
static uint16_t t1_cmp_rr(uint32_t rn, uint32_t rm) {
    if (rn < 8u && rm < 8u) {
        return (uint16_t)(0x4280u | ((rm & 7u) << 3u) | (rn & 7u));
    }
    return (uint16_t)(0x4500u | ((rn & 8u) << 4u) | ((rm & 15u) << 3u) | (rn & 7u));
}
static uint16_t t1_tst(uint32_t rn, uint32_t rm) {
    return (uint16_t)(0x4200u | ((rm & 7u) << 3u) | (rn & 7u));
}

/* Sign/Zero Extensions */
static uint16_t t1_sxth(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0xB200u | ((rm & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_sxtb(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0xB240u | ((rm & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_uxth(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0xB280u | ((rm & 7u) << 3u) | (rd & 7u));
}
static uint16_t t1_uxtb(uint32_t rd, uint32_t rm) {
    return (uint16_t)(0xB2C0u | ((rm & 7u) << 3u) | (rd & 7u));
}

/* Loads & Stores */
static uint16_t t1_ldr_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x6800u | (((imm >> 2u) & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_ldrh_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x8800u | (((imm >> 1u) & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_ldrb_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x7800u | ((imm & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_ldr_sp(uint32_t rt, uint32_t imm) {
    return (uint16_t)(0x9800u | ((rt & 7u) << 8u) | ((imm >> 2u) & 0xFFu));
}
static uint16_t t1_ldr_pc(uint32_t rt, uint32_t imm8_words) {
    return (uint16_t)(0x4800u | ((rt & 7u) << 8u) | (imm8_words & 0xFFu));
}

static uint16_t t1_str_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x6000u | (((imm >> 2u) & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_strh_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x8000u | (((imm >> 1u) & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_strb_imm(uint32_t rt, uint32_t rn, uint32_t imm) {
    return (uint16_t)(0x7000u | ((imm & 31u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_str_sp(uint32_t rt, uint32_t imm) {
    return (uint16_t)(0x9000u | ((rt & 7u) << 8u) | ((imm >> 2u) & 0xFFu));
}

static uint16_t t1_ldr_reg(uint32_t rt, uint32_t rn, uint32_t rm, uint8_t width, bool is_signed) {
    uint32_t base = (width == 1u) ? (is_signed ? 0x5600u : 0x5C00u)
                  : (width == 2u) ? (is_signed ? 0x5E00u : 0x5A00u)
                                  : 0x5800u;
    return (uint16_t)(base | ((rm & 7u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}
static uint16_t t1_str_reg(uint32_t rt, uint32_t rn, uint32_t rm, uint8_t width) {
    uint32_t base = (width == 1u) ? 0x5400u : (width == 2u) ? 0x5200u : 0x5000u;
    return (uint16_t)(base | ((rm & 7u) << 6u) | ((rn & 7u) << 3u) | (rt & 7u));
}

/* Push / Pop */
static uint16_t t1_push(uint32_t lo_mask) {
    return (uint16_t)(0xB400u | ((lo_mask & (1u << 14u)) ? 0x0100u : 0u) | (lo_mask & 0xFFu));
}
static uint16_t t1_pop(uint32_t lo_mask) {
    return (uint16_t)(0xBC00u | ((lo_mask & (1u << 15u)) ? 0x0100u : 0u) | (lo_mask & 0xFFu));
}

/* Branches & Calls */
static uint16_t t1_bcc(MCond cc, int32_t delta) {
    return (uint16_t)(0xD000u | (t1_cond_code(cc) << 8u) | (((uint32_t)delta >> 1u) & 0xFFu));
}
static uint16_t t1_b(int32_t delta) {
    return (uint16_t)(0xE000u | (((uint32_t)delta >> 1u) & 0x7FFu));
}
static uint16_t t1_bx(uint32_t rm) {
    return (uint16_t)(0x4700u | ((rm & 15u) << 3u));
}
static uint16_t t1_blx(uint32_t rm) {
    return (uint16_t)(0x4780u | ((rm & 15u) << 3u));
}

/* Barriers & System (ARMv6-M) */
static void emit_dmb_sy(T1EncCtx *ctx) {
    emit32_t1(ctx, 0xF3BFu, 0x8F5Fu);
}
static void emit_mrs_primask(T1EncCtx *ctx, uint32_t rd) {
    emit32_t1(ctx, 0xF3EFu, (uint16_t)(0x8010u | ((rd & 15u) << 8u)));
}
static void emit_msr_primask(T1EncCtx *ctx, uint32_t rn) {
    emit32_t1(ctx, (uint16_t)(0xF380u | (rn & 15u)), 0x8810u);
}
static void emit_cpsid_i(T1EncCtx *ctx) {
    emit16(ctx, 0xB672u);
}
static void emit_bl_sym(T1EncCtx *ctx, uint32_t sym_idx) {
    uint64_t pos = cur_pos(ctx);
    /* SHT_REL R_ARM_THM_CALL: encode -4 in the two 16-bit halfwords (0xF7FF, 0xFFFE) */
    emit32_t1(ctx, 0xF7FFu, 0xFFFEu);
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos, sym_idx, R_ARM_THM_CALL, 0);
}

/* ARMv8-M Baseline 32-bit T32 helpers (movw, movt, sdiv, udiv, b.w, cbz/cbnz, lda/stl) */
static void emit_t32_movw(T1EncCtx *ctx, uint32_t rd, uint16_t imm16) {
    uint16_t hw1 = (uint16_t)(0xF240u | (((imm16 >> 11u) & 1u) << 10u) | ((imm16 >> 12u) & 0xFu));
    uint16_t hw2 = (uint16_t)((((imm16 >> 8u) & 7u) << 12u) | ((rd & 15u) << 8u) | (imm16 & 0xFFu));
    emit32_t1(ctx, hw1, hw2);
}

static void emit_t32_movt(T1EncCtx *ctx, uint32_t rd, uint16_t imm16) {
    uint16_t hw1 = (uint16_t)(0xF2C0u | (((imm16 >> 11u) & 1u) << 10u) | ((imm16 >> 12u) & 0xFu));
    uint16_t hw2 = (uint16_t)((((imm16 >> 8u) & 7u) << 12u) | ((rd & 15u) << 8u) | (imm16 & 0xFFu));
    emit32_t1(ctx, hw1, hw2);
}

static void make_t32_b_w(int32_t delta, uint16_t *hw1_out, uint16_t *hw2_out) {
    uint32_t u = (uint32_t)delta;
    uint32_t s  = (u >> 24u) & 1u;
    uint32_t i1 = (u >> 23u) & 1u;
    uint32_t i2 = (u >> 22u) & 1u;
    uint32_t j1 = (~(i1 ^ s)) & 1u;
    uint32_t j2 = (~(i2 ^ s)) & 1u;
    *hw1_out = (uint16_t)(0xF000u | (s << 10u) | ((u >> 12u) & 0x3FFu));
    *hw2_out = (uint16_t)(0x9000u | (j1 << 13u) | (j2 << 11u) | ((u >> 1u) & 0x7FFu));
}

static bool patch_b24(T1EncCtx *ctx, uint64_t br_pos, uint64_t tgt_pos) {
    int64_t delta = (int64_t)tgt_pos - (int64_t)(br_pos + 4u);
    if ((delta & 1) != 0 || delta < -16777216 || delta > 16777214) return false;
    uint16_t hw1 = 0u, hw2 = 0u;
    make_t32_b_w((int32_t)delta, &hw1, &hw2);
    pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, br_pos,      hw1);
    pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, br_pos + 2u, hw2);
    return true;
}

static bool patch_cbz(T1EncCtx *ctx, uint64_t br_pos, uint64_t tgt_pos) {
    int64_t delta = (int64_t)tgt_pos - (int64_t)(br_pos + 4u);
    if ((delta & 1) != 0 || delta < 0 || delta > 126) return false;
    const uint8_t *p = ctx->base.obj->secs[ctx->cur_sec].data + br_pos;
    uint16_t orig = (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u));
    uint32_t u = (uint32_t)delta;
    uint16_t patched = (uint16_t)((orig & 0xFD07u) | (((u >> 6u) & 1u) << 9u) | (((u >> 1u) & 0x1Fu) << 3u));
    pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, br_pos, patched);
    return true;
}

/* =========================================================================
 * Fixup & Branch Patching Helpers
 * ========================================================================= */

static void add_fixup(T1EncCtx *ctx, T1FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, int64_t addend) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        T1Fixup *nf = (T1Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(T1Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    T1Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->src_blk  = ctx->cur_blk;
    fx->target_b = target_b;
    fx->addend   = addend;
}

static bool patch_b8(T1EncCtx *ctx, uint64_t br_pos, uint64_t tgt_pos) {
    int64_t delta = (int64_t)tgt_pos - (int64_t)(br_pos + 4u);
    if ((delta & 1) != 0 || delta < -256 || delta > 254) return false;
    const uint8_t *p = ctx->base.obj->secs[ctx->cur_sec].data + br_pos;
    uint16_t orig = (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u));
    uint16_t patched = (uint16_t)((orig & 0xFF00u) | (((uint32_t)(int32_t)delta >> 1u) & 0xFFu));
    pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, br_pos, patched);
    return true;
}

static bool patch_b11(T1EncCtx *ctx, uint64_t br_pos, uint64_t tgt_pos) {
    int64_t delta = (int64_t)tgt_pos - (int64_t)(br_pos + 4u);
    if ((delta & 1) != 0 || delta < -2048 || delta > 2046) return false;
    uint16_t patched = t1_b((int32_t)delta);
    pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, br_pos, patched);
    return true;
}

/* =========================================================================
 * Inline Literal Pool Management (ldr rN, [pc, #imm8*4])
 * ========================================================================= */

static uint32_t add_lit_entry(T1EncCtx *ctx, const T1LitEntry *e) {
    if (e->kind != T1_LIT_JT) {
        for (uint32_t i = 0u; i < ctx->lit_ent_len; ++i) {
            const T1LitEntry *cur = &ctx->lit_ents[i];
            if (cur->kind != e->kind) continue;
            if (e->kind == T1_LIT_CONST && cur->val == e->val) return i;
            if (e->kind == T1_LIT_SYM && cur->sym_idx == e->sym_idx && cur->addend == e->addend) return i;
            if (e->kind == T1_LIT_BLK && cur->target_blk == e->target_blk) return i;
        }
    }
    if (ctx->lit_ent_len == ctx->lit_ent_cap) {
        uint32_t nc = ctx->lit_ent_cap ? ctx->lit_ent_cap * 2u : 32u;
        T1LitEntry *ne = (T1LitEntry *)realloc(ctx->lit_ents, (size_t)nc * sizeof(T1LitEntry));
        if (!ne) abort();
        ctx->lit_ents    = ne;
        ctx->lit_ent_cap = nc;
    }
    uint32_t idx = ctx->lit_ent_len++;
    ctx->lit_ents[idx] = *e;
    return idx;
}

static uint32_t emit_ldr_lit(T1EncCtx *ctx, uint32_t rt, const T1LitEntry *e) {
    uint64_t pos = cur_pos(ctx);
    if (ctx->lit_ref_len == 0u) {
        ctx->lit_first_pos = pos;
    }
    uint32_t ent_idx = add_lit_entry(ctx, e);
    if (ctx->lit_ref_len == ctx->lit_ref_cap) {
        uint32_t nc = ctx->lit_ref_cap ? ctx->lit_ref_cap * 2u : 32u;
        T1LitRef *nr = (T1LitRef *)realloc(ctx->lit_refs, (size_t)nc * sizeof(T1LitRef));
        if (!nr) abort();
        ctx->lit_refs    = nr;
        ctx->lit_ref_cap = nc;
    }
    T1LitRef *rf = &ctx->lit_refs[ctx->lit_ref_len++];
    rf->ldr_pos = pos;
    rf->rt      = rt & 7u;
    rf->ent_idx = ent_idx;
    emit16(ctx, t1_ldr_pc(rt, 0u));
    return ent_idx;
}

static void emit_ldr_lit_const(T1EncCtx *ctx, MPReg lo, uint32_t val) {
    T1LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind = T1_LIT_CONST;
    e.val  = val;
    (void)emit_ldr_lit(ctx, rnum(lo), &e);
}

static void emit_ldr_lit_sym(T1EncCtx *ctx, MPReg lo, uint32_t sym_idx, int64_t addend) {
    T1LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind    = T1_LIT_SYM;
    e.sym_idx = sym_idx;
    e.addend  = addend;
    (void)emit_ldr_lit(ctx, rnum(lo), &e);
}

static void emit_ldr_lit_blk(T1EncCtx *ctx, MPReg lo, uint32_t target_blk) {
    T1LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind       = T1_LIT_BLK;
    e.target_blk = target_blk;
    (void)emit_ldr_lit(ctx, rnum(lo), &e);
}

static uint32_t emit_ldr_lit_jt(T1EncCtx *ctx, MPReg lo) {
    T1LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind = T1_LIT_JT;
    return emit_ldr_lit(ctx, rnum(lo), &e);
}

static void flush_ltorg(T1EncCtx *ctx, bool after_uncond) {
    if (ctx->lit_ref_len == 0u) return;

    uint64_t b_skip_pos = 0u;
    if (!after_uncond) {
        b_skip_pos = cur_pos(ctx);
        emit16(ctx, t1_b(0));
    }

    pir_obj_sec_align(ctx->base.obj, ctx->cur_sec, 4u);

    for (uint32_t i = 0u; i < ctx->lit_ent_len; ++i) {
        T1LitEntry *e = &ctx->lit_ents[i];
        uint64_t wpos = cur_pos(ctx);
        e->emitted_pos = wpos;
        switch (e->kind) {
            case T1_LIT_CONST:
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, e->val);
                break;
            case T1_LIT_SYM:
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, wpos, e->sym_idx, PIR_REL_ABS32, e->addend);
                break;
            case T1_LIT_BLK:
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                add_fixup(ctx, T1_FIX_WORD_BLK, ctx->cur_sec, wpos, e->target_blk, 0);
                break;
            case T1_LIT_JT:
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                break;
        }
    }

    for (uint32_t r = 0u; r < ctx->lit_ref_len; ++r) {
        const T1LitRef *rf = &ctx->lit_refs[r];
        uint64_t wpos = ctx->lit_ents[rf->ent_idx].emitted_pos;
        uint64_t pc   = (rf->ldr_pos + 4u) & ~(uint64_t)3u;
        if (wpos < pc || ((wpos - pc) & 3u) != 0u || ((wpos - pc) >> 2u) > 255u) {
            ctx->encode_err = true;
            continue;
        }
        uint32_t imm8 = (uint32_t)((wpos - pc) >> 2u);
        pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, rf->ldr_pos, t1_ldr_pc(rf->rt, imm8));
    }

    if (!after_uncond) {
        if (!patch_b11(ctx, b_skip_pos, cur_pos(ctx))) {
            ctx->encode_err = true;
        }
    }

    ctx->lit_ent_len   = 0u;
    ctx->lit_ref_len   = 0u;
    ctx->lit_first_pos = 0u;
}

static void maybe_flush_ltorg(T1EncCtx *ctx, bool after_uncond) {
    if (ctx->lit_ref_len == 0u) return;
    if (after_uncond) {
        flush_ltorg(ctx, true);
        return;
    }
    uint64_t worst_end = cur_pos(ctx) + 4u + (uint64_t)ctx->lit_ent_len * 4u;
    uint64_t span = (worst_end > ctx->lit_first_pos) ? (worst_end - ctx->lit_first_pos) : 0u;
    bool in_loop = (ctx->blk_in_loop != NULL && ctx->blk_in_loop[ctx->cur_blk]);
    uint64_t limit = in_loop ? 720u : 560u;
    if (span >= limit) {
        flush_ltorg(ctx, false);
    }
}

/* =========================================================================
 * Scratch Register Selection & Core Thumb-1 Synthesis Helpers
 * ========================================================================= */

static MPReg pick_scratch_lo_with_live(const T1EncCtx *ctx, uint32_t avoid_mask,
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

static MPReg pick_scratch_lo(const T1EncCtx *ctx, uint32_t avoid_mask, bool *out_need_push) {
    return pick_scratch_lo_with_live(ctx, avoid_mask, ctx->cur_live_after, out_need_push);
}

static bool is_clobberable_lo(const T1EncCtx *ctx, MPReg r) {
    uint32_t rn = rnum(r);
    uint32_t lim = ctx->has_fixed_fp ? 7u : 8u;
    if (rn >= lim) return false;
    if (rn >= 4u && (ctx->saved_lo_mask & (1u << rn)) == 0u) return false;
    return true;
}

static bool is_dead_clobberable_lo(const T1EncCtx *ctx, MPReg r) {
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

static void emit_push_mask(T1EncCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    inv_cache(ctx);
    emit16(ctx, t1_push(lo_mask));
}

static void emit_pop_mask(T1EncCtx *ctx, uint32_t lo_mask) {
    if (lo_mask == 0u) return;
    inv_cache(ctx);
    emit16(ctx, t1_pop(lo_mask));
}

static bool rewrite_fp_to_sp(const T1EncCtx *ctx, MPReg *base, int64_t *disp, uint8_t width) {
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

static void emit_li32_lo(T1EncCtx *ctx, MPReg lo, uint32_t val) {
    uint32_t d = rnum(lo);
    inv_cache_reg(ctx, lo);
    if (val <= 255u) {
        emit16(ctx, t1_movs_imm(d, val));
        set_z_flag(ctx, lo, true);
    } else if (val >= 0xFFFFFF00u) {
        emit16(ctx, t1_movs_imm(d, ~val));
        emit16(ctx, t1_mvns(d, d));
        set_z_flag(ctx, lo, true);
    } else if (pir_arm_has_movw_movt(ctx->base.target)) {
        uint16_t l16 = (uint16_t)(val & 0xFFFFu);
        uint16_t h16 = (uint16_t)((val >> 16u) & 0xFFFFu);
        emit_t32_movw(ctx, d, l16);
        if (h16 != 0u) emit_t32_movt(ctx, d, h16);
        if (ctx->last_z_reg == lo) inv_flags(ctx);
    } else {
        emit_ldr_lit_const(ctx, lo, val);
        if (ctx->last_z_reg == lo) inv_flags(ctx);
    }
}

static void emit_li32(T1EncCtx *ctx, MPReg dst, uint32_t val) {
    if (is_lo(dst)) {
        emit_li32_lo(ctx, dst, val);
        return;
    }
    if (pir_arm_has_movw_movt(ctx->base.target)) {
        inv_cache_reg(ctx, dst);
        uint32_t d = rnum(dst);
        uint16_t l16 = (uint16_t)(val & 0xFFFFu);
        uint16_t h16 = (uint16_t)((val >> 16u) & 0xFFFFu);
        emit_t32_movw(ctx, d, l16);
        if (h16 != 0u) emit_t32_movt(ctx, d, h16);
        return;
    }
    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, reg_bit(dst), &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, val);
    emit16(ctx, t1_mov_any(rnum(dst), rnum(t)));
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    inv_flags(ctx);
}

static void emit_adj_sp(T1EncCtx *ctx, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) return;

    if (s32 > 0 && s32 <= 2032 && (s32 & 3) == 0) {
        int32_t rem = s32;
        while (rem > 0) {
            int32_t step = (rem > 508) ? 508 : rem;
            emit16(ctx, t1_add_sp_imm7((uint32_t)step));
            rem -= step;
        }
        return;
    }
    if (s32 < 0 && s32 >= -2032 && ((-s32) & 3) == 0) {
        int32_t rem = -s32;
        while (rem > 0) {
            int32_t step = (rem > 508) ? 508 : rem;
            emit16(ctx, t1_sub_sp_imm7((uint32_t)step));
            rem -= step;
        }
        return;
    }

    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, 0u, &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, (uint32_t)s32);
    emit16(ctx, t1_mov_any(12u, rnum(t)));
    inv_cache_reg(ctx, T2_R12);
    if (need_push) emit_pop_mask(ctx, reg_bit(t));
    emit16(ctx, t1_add_any(13u, 12u)); /* add sp, sp, r12 */
    inv_flags(ctx);
}

static void emit_add_imm32(T1EncCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    if (src == T2_FP_REG && dst != T2_SP) {
        rewrite_fp_to_sp(ctx, &src, &imm, 4u);
    }
    src = resolve_hi_alias(ctx, src);
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) {
            emit16(ctx, t1_mov_any(rnum(dst), rnum(src)));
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
        emit16(ctx, t1_add_rd_sp_imm8(rnum(dst), (uint32_t)s32));
        inv_cache_reg(ctx, dst);
        if (ctx->last_z_reg == dst) inv_flags(ctx);
        return;
    }
    if (is_lo(dst) && is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            emit16(ctx, t1_adds_imm3(rnum(dst), rnum(src), (uint32_t)s32));
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            emit16(ctx, t1_subs_imm3(rnum(dst), rnum(src), (uint32_t)(-s32)));
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            emit16(ctx, t1_adds_imm8(rnum(dst), (uint32_t)s32));
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            emit16(ctx, t1_subs_imm8(rnum(dst), (uint32_t)(-s32)));
            inv_cache_reg(ctx, dst);
            set_z_flag(ctx, dst, false);
            return;
        }
        if (dst != src) {
            emit_li32_lo(ctx, dst, (uint32_t)s32);
            emit16(ctx, t1_adds_rrr(rnum(dst), rnum(src), rnum(dst)));
            set_z_flag(ctx, dst, false);
            return;
        }
        bool need_push = false;
        MPReg t = pick_scratch_lo(ctx, reg_bit(dst), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(t));
        emit_li32_lo(ctx, t, (uint32_t)s32);
        emit16(ctx, t1_adds_rrr(rnum(dst), rnum(dst), rnum(t)));
        inv_cache_reg(ctx, dst);
        if (need_push) emit_pop_mask(ctx, reg_bit(t));
        set_z_flag(ctx, dst, false);
        return;
    }

    if (is_lo(dst) && dst != src) {
        emit_li32_lo(ctx, dst, (uint32_t)s32);
        emit16(ctx, t1_add_any(rnum(dst), rnum(src)));
        inv_flags(ctx);
        return;
    }

    if (is_lo(src) && is_dead_clobberable_lo(ctx, src) && s32 >= -255 && s32 <= 255) {
        emit_add_imm32(ctx, src, src, s32);
        emit16(ctx, t1_mov_any(rnum(dst), rnum(src)));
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
            emit16(ctx, t1_mov_any(rnum(t), 13u));
        } else {
            emit16(ctx, t1_add_rd_sp_imm8(rnum(t), (uint32_t)adj));
        }
    } else {
        emit_li32_lo(ctx, t, (uint32_t)adj);
        emit16(ctx, t1_add_any(rnum(t), rnum(src)));
    }
    emit16(ctx, t1_mov_any(rnum(dst), rnum(t)));
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    inv_flags(ctx);
}

static void emit_t1_cmp_imm(T1EncCtx *ctx, MPReg lhs, uint32_t imm, uint32_t extra_avoid) {
    if (is_lo(lhs) && imm <= 255u) {
        emit16(ctx, t1_cmp_imm(rnum(lhs), imm));
        inv_flags(ctx);
        return;
    }
    bool need_push = false;
    MPReg t = pick_scratch_lo(ctx, reg_bit(lhs) | extra_avoid, &need_push);
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    emit_li32_lo(ctx, t, imm);
    emit16(ctx, t1_cmp_rr(rnum(lhs), rnum(t)));
    if (need_push) emit_pop_mask(ctx, reg_bit(t)); /* pop preserves APSR flags */
    inv_flags(ctx);
}

static void emit_ld_lo(T1EncCtx *ctx, MPReg dst_lo, MPReg base_lo, int64_t disp,
                       uint8_t width, bool is_signed) {
    uint32_t d = rnum(dst_lo);
    uint32_t b = rnum(base_lo);
    uint32_t u = (uint32_t)disp;
    if (width == 1u)      emit16(ctx, t1_ldrb_imm(d, b, u));
    else if (width == 2u) emit16(ctx, t1_ldrh_imm(d, b, u));
    else                  emit16(ctx, t1_ldr_imm(d, b, u));

    if (is_signed && width == 1u) {
        emit16(ctx, t1_sxtb(d, d));
    } else if (is_signed && width == 2u) {
        emit16(ctx, t1_sxth(d, d));
    }
    inv_cache_reg(ctx, dst_lo);
    if (ctx->last_z_reg == dst_lo) inv_flags(ctx);
}

static void emit_st_lo(T1EncCtx *ctx, MPReg src_lo, MPReg base_lo, int64_t disp, uint8_t width) {
    uint32_t s = rnum(src_lo);
    uint32_t b = rnum(base_lo);
    uint32_t u = (uint32_t)disp;
    if (width == 1u)      emit16(ctx, t1_strb_imm(s, b, u));
    else if (width == 2u) emit16(ctx, t1_strh_imm(s, b, u));
    else                  emit16(ctx, t1_str_imm(s, b, u));
}

static void emit_load(T1EncCtx *ctx, MPReg dst, MPReg base, int64_t disp,
                      uint8_t width, bool is_signed) {
    rewrite_fp_to_sp(ctx, &base, &disp, width);
    base = resolve_hi_alias(ctx, base);
    inv_cache_reg(ctx, dst);

    if (base == T2_SP && is_lo(dst) && width == 4u &&
        disp >= 0 && disp <= 1020 && (disp & 3) == 0) {
        emit16(ctx, t1_ldr_sp(rnum(dst), (uint32_t)disp));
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

    if (base == T2_SP && is_lo(dst) && width < 4u && disp >= 0 && disp <= 1023 &&
        (width != 2u || (disp & 1) == 0)) {
        int64_t aligned = disp & ~(int64_t)3;
        int64_t rem     = disp & 3;
        if (aligned == 0) {
            emit16(ctx, t1_mov_any(rnum(dst), 13u));
        } else {
            emit16(ctx, t1_add_rd_sp_imm8(rnum(dst), (uint32_t)aligned));
        }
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

    bool need_push = false;
    MPReg t = (is_lo(base) && is_dead_clobberable_lo(ctx, base))
              ? base
              : pick_scratch_lo(ctx, reg_bit(base), &need_push);
    int64_t adj_disp = (base == T2_SP && need_push) ? (disp + 4) : disp;
    if (need_push) emit_push_mask(ctx, reg_bit(t));
    else inv_cache_reg(ctx, t);
    if (base == T2_SP && width == 4u && adj_disp >= 0 && adj_disp <= 1020 && (adj_disp & 3) == 0) {
        emit16(ctx, t1_ldr_sp(rnum(t), (uint32_t)adj_disp));
    } else if (is_lo(base) && adj_disp >= 0 &&
               ((width == 4u && adj_disp <= 124 && (adj_disp & 3) == 0) ||
                (width == 2u && adj_disp <= 62  && (adj_disp & 1) == 0) ||
                (width == 1u && adj_disp <= 31))) {
        emit_ld_lo(ctx, t, base, adj_disp, width, is_signed);
    } else {
        emit_add_imm32(ctx, t, base, adj_disp);
        emit_ld_lo(ctx, t, t, 0, width, is_signed);
    }
    emit16(ctx, t1_mov_any(rnum(dst), rnum(t)));
    if (need_push) {
        emit_pop_mask(ctx, reg_bit(t));
    } else {
        inv_cache_reg(ctx, dst);
        set_hi_alias(ctx, dst, t);
    }
    if (ctx->last_z_reg == t) inv_flags(ctx);
}

static void emit_store(T1EncCtx *ctx, MPReg src, MPReg base, int64_t disp, uint8_t width) {
    rewrite_fp_to_sp(ctx, &base, &disp, width);
    src  = resolve_hi_alias(ctx, src);
    base = resolve_hi_alias(ctx, base);

    if (base == T2_SP && is_lo(src) && width == 4u &&
        disp >= 0 && disp <= 1020 && (disp & 3) == 0) {
        emit16(ctx, t1_str_sp(rnum(src), (uint32_t)disp));
        return;
    }
    if (is_lo(src) && is_lo(base) && disp >= 0) {
        if ((width == 4u && disp <= 124 && (disp & 3) == 0) ||
            (width == 2u && disp <= 62  && (disp & 1) == 0) ||
            (width == 1u && disp <= 31)) {
            emit_st_lo(ctx, src, base, disp, width);
            return;
        }
    }

    if (!is_lo(src) && base == T2_SP && width == 4u && disp >= 0 && disp <= 1016 && (disp & 3) == 0) {
        bool need_push = false;
        MPReg sv = pick_scratch_lo(ctx, reg_bit(src), &need_push);
        int64_t adj_disp = need_push ? (disp + 4) : disp;
        if (need_push) emit_push_mask(ctx, reg_bit(sv));
        else inv_cache_reg(ctx, sv);
        emit16(ctx, t1_mov_any(rnum(sv), rnum(src)));
        emit16(ctx, t1_str_sp(rnum(sv), (uint32_t)adj_disp));
        if (need_push) emit_pop_mask(ctx, reg_bit(sv));
        else set_hi_alias(ctx, src, sv);
        if (ctx->last_z_reg == sv) inv_flags(ctx);
        return;
    }

    if (!is_lo(src) && is_lo(base) && disp >= 0 &&
        ((width == 4u && disp <= 124 && (disp & 3) == 0) ||
         (width == 2u && disp <= 62  && (disp & 1) == 0) ||
         (width == 1u && disp <= 31))) {
        bool need_push = false;
        MPReg sv = pick_scratch_lo(ctx, reg_bit(src) | reg_bit(base), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(sv));
        else inv_cache_reg(ctx, sv);
        emit16(ctx, t1_mov_any(rnum(sv), rnum(src)));
        emit_st_lo(ctx, sv, base, disp, width);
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
        emit16(ctx, t1_mov_any(rnum(sv), rnum(src)));
    }
    int64_t adj_disp = (base == T2_SP) ? (disp + (int64_t)(n_push * 4u)) : disp;
    if (adj_disp == 0 && is_lo(base)) {
        emit_st_lo(ctx, sv, base, 0, width);
    } else if (base == T2_SP && width < 4u && adj_disp >= 0 && adj_disp <= 1023 &&
               (width != 2u || (adj_disp & 1) == 0)) {
        int64_t aligned = adj_disp & ~(int64_t)3;
        int64_t rem     = adj_disp & 3;
        if (aligned == 0) emit16(ctx, t1_mov_any(rnum(ea), 13u));
        else              emit16(ctx, t1_add_rd_sp_imm8(rnum(ea), (uint32_t)aligned));
        emit_st_lo(ctx, sv, ea, rem, width);
    } else {
        emit_add_imm32(ctx, ea, base, adj_disp);
        emit_st_lo(ctx, sv, ea, 0, width);
    }
    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
    inv_flags(ctx);
}

static void emit_alu2_lo(T1EncCtx *ctx, T1AluOp op, bool commutative,
                         MPReg d, MPReg a, MPReg b) {
    bool nz_signed = (op != T1_ALU_MUL);
    if (d == a) {
        emit16(ctx, t1_alu2(op, rnum(d), rnum(b)));
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, nz_signed);
    } else if (d != b) {
        emit16(ctx, t1_mov_any(rnum(d), rnum(a)));
        emit16(ctx, t1_alu2(op, rnum(d), rnum(b)));
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, nz_signed);
    } else if (commutative) {
        emit16(ctx, t1_alu2(op, rnum(d), rnum(a)));
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, nz_signed);
    } else if (is_dead_clobberable_lo(ctx, a)) {
        inv_cache_reg(ctx, a);
        emit16(ctx, t1_alu2(op, rnum(a), rnum(b)));
        emit16(ctx, t1_mov_any(rnum(d), rnum(a)));
        inv_cache_reg(ctx, d);
        set_z_flag(ctx, d, nz_signed);
    } else {
        bool need_push = false;
        MPReg t = pick_scratch_lo(ctx, reg_bit(d) | reg_bit(a) | reg_bit(b), &need_push);
        if (need_push) emit_push_mask(ctx, reg_bit(t));
        else inv_cache_reg(ctx, t);
        emit16(ctx, t1_mov_any(rnum(t), rnum(a)));
        emit16(ctx, t1_alu2(op, rnum(t), rnum(b)));
        emit16(ctx, t1_mov_any(rnum(d), rnum(t)));
        inv_cache_reg(ctx, d);
        if (need_push) emit_pop_mask(ctx, reg_bit(t));
        set_z_flag(ctx, d, nz_signed);
    }
}

static void emit_binop_rr(T1EncCtx *ctx, T1AluOp op, bool is_3op, bool commutative,
                          MPReg d, MPReg a, MPReg b) {
    a = resolve_hi_alias(ctx, a);
    b = resolve_hi_alias(ctx, b);
    if (is_3op && commutative && op == T1_ALU_ADD && (!is_lo(d) || !is_lo(a) || !is_lo(b))) {
        if (d == a && d != T2_SP && b != T2_SP) {
            emit16(ctx, t1_add_any(rnum(d), rnum(b)));
            inv_cache_reg(ctx, d);
            inv_flags(ctx);
            return;
        }
        if (d == b && d != T2_SP && a != T2_SP) {
            emit16(ctx, t1_add_any(rnum(d), rnum(a)));
            inv_cache_reg(ctx, d);
            inv_flags(ctx);
            return;
        }
        if (is_lo(d) && d != a && d != b && a != T2_SP && b != T2_SP) {
            emit16(ctx, t1_mov_any(rnum(d), rnum(a)));
            emit16(ctx, t1_add_any(rnum(d), rnum(b)));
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
        if (is_lo(d) && d != b) {
            la = d;
        } else {
            bool np = false;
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
        emit16(ctx, t1_mov_any(rnum(la), rnum(a)));
    }
    if (!is_lo(b) && b != a) {
        emit16(ctx, t1_mov_any(rnum(lb), rnum(b)));
    }

    if (is_3op) {
        if (op == T1_ALU_ADD) emit16(ctx, t1_adds_rrr(rnum(ld), rnum(la), rnum(lb)));
        else                  emit16(ctx, t1_subs_rrr(rnum(ld), rnum(la), rnum(lb)));
        set_z_flag(ctx, ld, false);
    } else if (!commutative && la_is_fresh_scratch && ld == lb) {
        emit16(ctx, t1_alu2(op, rnum(la), rnum(lb)));
        emit16(ctx, t1_mov_any(rnum(ld), rnum(la)));
        inv_flags(ctx);
    } else {
        emit_alu2_lo(ctx, op, commutative, ld, la, lb);
    }

    inv_cache_reg(ctx, d);
    if (!is_lo(d)) {
        emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
        if (save_mask == 0u) set_hi_alias(ctx, d, ld);
        inv_flags(ctx);
    }
    if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
}

/* Conservative byte distance from current block to target block, including pending pool slack. */
static uint32_t est_branch_dist(const T1EncCtx *ctx, uint32_t tb) {
    if (!ctx->blk_off || !ctx->blk_size) return 99999u;
    uint32_t cb = ctx->cur_blk;
    uint32_t ltorg_slack = ctx->lit_ent_len * 4u + 16u;
    if (tb > cb) {
        uint32_t from = ctx->blk_off[cb] + ctx->blk_size[cb];
        return ((ctx->blk_off[tb] > from) ? (ctx->blk_off[tb] - from) : 0u) + ltorg_slack;
    }
    return ((ctx->blk_off[cb] + ctx->blk_size[cb]) - ctx->blk_off[tb]) + ltorg_slack;
}

static void emit_branch_blk(T1EncCtx *ctx, uint32_t blk_id) {
    inv_cache(ctx);
    uint32_t tb = redir_blk(ctx, blk_id);
    bool b11_ok = false;
    if (tb <= ctx->cur_blk && ctx->actual_blk_off) {
        int64_t back_delta = (int64_t)ctx->actual_blk_off[tb] - (int64_t)(cur_pos(ctx) + 4u);
        b11_ok = (back_delta >= -2048 && back_delta <= 2046);
    } else if (ctx->relax_level < 2u &&
               (!ctx->blk_relax_b11 || !ctx->blk_relax_b11[ctx->cur_blk]) &&
               est_branch_dist(ctx, tb) <= 3200u) {
        b11_ok = true;
    }
    if (b11_ok) {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, t1_b(0));
        add_fixup(ctx, T1_FIX_B11, ctx->cur_sec, pos, tb, 0);
    } else if (pir_arm_has_movw_movt(ctx->base.target)) {
        uint64_t pos = cur_pos(ctx);
        emit32_t1(ctx, 0xF000u, 0x9000u);
        add_fixup(ctx, T1_FIX_B24, ctx->cur_sec, pos, tb, 0);
    } else {
        bool np = false;
        MPReg t = pick_scratch_lo(ctx, 0u, &np);
        if (np) emit_push_mask(ctx, reg_bit(t));
        emit_ldr_lit_blk(ctx, t, tb);
        emit16(ctx, t1_mov_any(12u, rnum(t)));
        if (np) emit_pop_mask(ctx, reg_bit(t));
        emit16(ctx, t1_bx(12u));
    }
    inv_flags(ctx);
}

static bool t1_can_b8_blk(const T1EncCtx *ctx, uint32_t tb) {
    if (tb <= ctx->cur_blk && ctx->actual_blk_off) {
        int64_t back_delta = (int64_t)ctx->actual_blk_off[tb] - (int64_t)(cur_pos(ctx) + 4u);
        return back_delta >= -256 && back_delta <= 254;
    }
    return ctx->relax_level == 0u &&
           (!ctx->blk_relax_b8 || !ctx->blk_relax_b8[ctx->cur_blk]) &&
           est_branch_dist(ctx, tb) <= 1200u;
}

static void emit_cond_branch_blk(T1EncCtx *ctx, MCond cc, uint32_t blk_id) {
    inv_cache(ctx);
    uint32_t tb = redir_blk(ctx, blk_id);
    if (t1_can_b8_blk(ctx, tb)) {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, t1_bcc(cc, 0));
        add_fixup(ctx, T1_FIX_B8, ctx->cur_sec, pos, tb, 0);
        return;
    }
    MCond inv = pir_asm_invert_cond(cc);
    uint64_t br_pos = cur_pos(ctx);
    emit16(ctx, t1_bcc(inv, 0));
    emit_branch_blk(ctx, blk_id);
    if (!patch_b8(ctx, br_pos, cur_pos(ctx))) {
        ctx->encode_err = true;
    }
}

static void emit_t1_tst_op(T1EncCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                           uint32_t avoid_extra, MCond *io_cc) {
    inv_cache(ctx);
    MCond cc = *io_cc;
    if (rhs_op->kind == MOP_IMM) {
        uint32_t imm = (uint32_t)rhs_op->u.imm;
        if (is_lo(lhs) && imm != 0u && (imm & (imm - 1u)) == 0u &&
            (cc == MCOND_EQ || cc == MCOND_NE)) {
            uint32_t bit = 0u, v = imm;
            while ((v & 1u) == 0u) { v >>= 1u; bit++; }
            uint32_t sh = 31u - bit;
            if (sh == 0u) {
                emit16(ctx, t1_cmp_imm(rnum(lhs), 0u));
                inv_flags(ctx);
                *io_cc = (cc == MCOND_NE) ? MCOND_MI : MCOND_PL;
                return;
            }
            bool np = false;
            MPReg t = pick_scratch_lo(ctx, reg_bit(lhs) | avoid_extra, &np);
            if (!np || imm > 255u) {
                if (np) emit_push_mask(ctx, reg_bit(t));
                emit16(ctx, t1_lsls_imm(rnum(t), rnum(lhs), sh));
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
        if (!is_lo(lhs)) emit16(ctx, t1_mov_any(rnum(la), rnum(lhs)));
        emit_li32_lo(ctx, ti, imm);
        emit16(ctx, t1_tst(rnum(la), rnum(ti)));
        if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
        inv_flags(ctx);
        return;
    }
    MPReg rhs = rhs_op->u.preg;
    if (is_lo(lhs) && is_lo(rhs)) {
        emit16(ctx, t1_tst(rnum(lhs), rnum(rhs)));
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
        if (!is_lo(lhs)) emit16(ctx, t1_mov_any(rnum(la), rnum(lhs)));
        if (!is_lo(rhs) && rhs != lhs) emit16(ctx, t1_mov_any(rnum(lb), rnum(rhs)));
        emit16(ctx, t1_tst(rnum(la), rnum(lb)));
        if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
    }
    inv_flags(ctx);
}

static void emit_cond_cmp(T1EncCtx *ctx, const MInst *ins, MCond *out_cc) {
    MPReg op0_res = (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG)
                    ? resolve_hi_alias(ctx, ins->ops[0].u.preg) : MREG_NONE;
    MPReg op1_res = (ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG)
                    ? resolve_hi_alias(ctx, ins->ops[1].u.preg) : MREG_NONE;
    inv_cache(ctx);
    switch ((unsigned)ins->op) {
        case MI_T2_BC: {
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                MPReg alo = ins->ops[0].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                uint32_t avoid_lo = reg_bit(alo) |
                                    ((ins->ops[1].kind == MOP_PREG) ? reg_bit(ins->ops[1].u.preg) : 0u);
                if (ins->ops[5].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, ahi, (uint32_t)ins->ops[5].u.imm, avoid_lo);
                } else {
                    emit16(ctx, t1_cmp_rr(rnum(ahi), rnum(ins->ops[5].u.preg)));
                }
                uint64_t bne_pos = cur_pos(ctx);
                emit16(ctx, t1_bcc(MCOND_NE, 0));
                if (ins->ops[1].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, alo, (uint32_t)ins->ops[1].u.imm, 0u);
                } else {
                    emit16(ctx, t1_cmp_rr(rnum(alo), rnum(ins->ops[1].u.preg)));
                }
                if (!patch_b8(ctx, bne_pos, cur_pos(ctx))) ctx->encode_err = true;
                inv_flags(ctx);
                return;
            }
            if (ins->aux_id == 2u && ins->op_count == 6u) {
                MPReg alo = ins->ops[0].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                bool bhi_is_reg = (ins->ops[5].kind == MOP_PREG);
                MPReg bhi = bhi_is_reg ? ins->ops[5].u.preg : MREG_NONE;
                uint32_t avoid_hi = reg_bit(ahi) | (bhi_is_reg ? reg_bit(bhi) : 0u);
                if (ins->ops[1].kind == MOP_IMM) {
                    emit_t1_cmp_imm(ctx, alo, (uint32_t)ins->ops[1].u.imm, avoid_hi);
                } else {
                    emit16(ctx, t1_cmp_rr(rnum(alo), rnum(ins->ops[1].u.preg)));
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
                emit16(ctx, t1_mov_any(rnum(t1), rnum(ahi)));
                if (!bhi_is_reg) {
                    emit16(ctx, t1_movs_imm(rnum(t2), (uint32_t)ins->ops[5].u.imm));
                } else if (t2 != bhi) {
                    emit16(ctx, t1_mov_any(rnum(t2), rnum(bhi)));
                }
                emit16(ctx, t1_sbcs(rnum(t1), rnum(t2)));
                if (save != 0u) emit_pop_mask(ctx, save);
                inv_flags(ctx);
                return;
            }
            emit16(ctx, t1_cmp_rr(rnum(op0_res), rnum(op1_res)));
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
                if (is_lo(lhs) && imm != 0u && (imm & (imm - 1u)) == 0u &&
                    (cc == MCOND_EQ || cc == MCOND_NE)) {
                    uint32_t bit = 0u, v = imm;
                    while ((v & 1u) == 0u) { v >>= 1u; bit++; }
                    bool np = false;
                    MPReg t = pick_scratch_lo(ctx, reg_bit(lhs), &np);
                    if (!np) {
                        uint32_t sh = 31u - bit;
                        if (sh == 0u) {
                            emit16(ctx, t1_cmp_imm(rnum(lhs), 0u));
                        } else {
                            emit16(ctx, t1_lsls_imm(rnum(t), rnum(lhs), sh));
                        }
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
                if (!is_lo(lhs)) emit16(ctx, t1_mov_any(rnum(la), rnum(lhs)));
                emit_li32_lo(ctx, ti, imm);
                emit16(ctx, t1_tst(rnum(la), rnum(ti)));
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            } else {
                MPReg rhs = ins->ops[1].u.preg;
                if (is_lo(lhs) && is_lo(rhs)) {
                    emit16(ctx, t1_tst(rnum(lhs), rnum(rhs)));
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
                    if (!is_lo(lhs)) emit16(ctx, t1_mov_any(rnum(la), rnum(lhs)));
                    if (!is_lo(rhs) && rhs != lhs) emit16(ctx, t1_mov_any(rnum(lb), rnum(rhs)));
                    emit16(ctx, t1_tst(rnum(la), rnum(lb)));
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
                if (r == ctx->last_z_reg) return;
                emit16(ctx, t1_cmp_imm(rnum(r), 0u));
                inv_flags(ctx);
            } else {
                bool np = false;
                MPReg t = pick_scratch_lo(ctx, reg_bit(r), &np);
                if (np) emit_push_mask(ctx, reg_bit(t));
                emit16(ctx, t1_mov_any(rnum(t), rnum(r)));
                emit16(ctx, t1_cmp_imm(rnum(t), 0u));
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

/* =========================================================================
 * Main MIR Instruction Encoder
 * ========================================================================= */

static bool encode_inst(T1EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                uint32_t dn = rnum(d), sn = rnum(s);
                if ((is_lo(d) && sn >= 8u && sn < 13u && ctx->hi_alias[sn] == dn) ||
                    (is_lo(s) && dn >= 8u && dn < 13u && ctx->hi_alias[dn] == sn)) {
                    return true;
                }
                MPReg eff_s = resolve_hi_alias(ctx, s);
                emit16(ctx, t1_mov_any(dn, rnum(eff_s)));
                inv_cache_reg(ctx, d);
                if (dn >= 8u && dn < 13u && is_lo(eff_s)) set_hi_alias(ctx, d, eff_s);
                else if (is_lo(d) && sn >= 8u && sn < 13u) set_hi_alias(ctx, s, d);
                if (ctx->last_z_reg == d) inv_flags(ctx);
            }
            return true;
        }

        case MI_T2_SYM_ADDR: {
            MPReg dst = ins->ops[0].u.preg;
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[1].u.sym.name, false);
            int64_t off  = ins->ops[1].u.sym.offset;
            if (pir_arm_has_movw_movt(ctx->base.target)) {
                inv_cache_reg(ctx, dst);
                uint32_t d = rnum(dst);
                uint16_t imm_add = 0u;
                int64_t  rem_off = 0;
                if (off >= -32768 && off <= 32767) {
                    imm_add = (uint16_t)(int16_t)off;
                } else {
                    rem_off = off;
                }
                uint64_t p_lo = cur_pos(ctx);
                emit_t32_movw(ctx, d, imm_add);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p_lo, sym, R_ARM_THM_MOVW_ABS_NC, 0);
                uint64_t p_hi = cur_pos(ctx);
                emit_t32_movt(ctx, d, imm_add);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p_hi, sym, R_ARM_THM_MOVT_ABS, 0);
                if (rem_off != 0) emit_add_imm32(ctx, dst, dst, rem_off);
                if (ctx->last_z_reg == dst) inv_flags(ctx);
                return true;
            }
            if (is_lo(dst) && !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                uint32_t dn = rnum(dst);
                if (ctx->lo_sym[dn] == sym && ctx->lo_sym_off[dn] == off) {
                    return true;
                }
                for (uint32_t k = 0u; k < 8u; ++k) {
                    if (ctx->lo_sym[k] == sym && ctx->lo_sym_off[k] == off) {
                        emit16(ctx, t1_mov_any(dn, k));
                        inv_cache_reg(ctx, dst);
                        ctx->lo_sym[dn]     = sym;
                        ctx->lo_sym_off[dn] = off;
                        if (ctx->last_z_reg == dst) inv_flags(ctx);
                        return true;
                    }
                }
            }
            bool np = false;
            MPReg lo = is_lo(dst) ? dst : pick_scratch_lo(ctx, reg_bit(dst), &np);
            if (!is_lo(dst) && np) emit_push_mask(ctx, reg_bit(lo));
            else inv_cache_reg(ctx, lo);
            emit_ldr_lit_sym(ctx, lo, sym, off);
            if (!is_lo(dst)) {
                emit16(ctx, t1_mov_any(rnum(dst), rnum(lo)));
                if (np) {
                    emit_pop_mask(ctx, reg_bit(lo));
                } else {
                    inv_cache_reg(ctx, dst);
                    set_hi_alias(ctx, dst, lo);
                    if (!ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                        ctx->lo_sym[rnum(lo)]     = sym;
                        ctx->lo_sym_off[rnum(lo)] = off;
                    }
                }
            } else if (!ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) {
                ctx->lo_sym[rnum(dst)]     = sym;
                ctx->lo_sym_off[rnum(dst)] = off;
            }
            if (ctx->last_z_reg == dst || ctx->last_z_reg == lo) inv_flags(ctx);
            return true;
        }

        case MI_T2_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                      ins->ops[2].u.imm, ins->width, ins->is_signed);
            return true;

        case MI_T2_ST:
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                       ins->ops[2].u.imm, ins->width);
            return true;

        case MI_T2_LD_IDX: {
            MPReg d = ins->ops[0].u.preg;
            MPReg b = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg x = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            if (is_lo(d) && is_lo(b) && is_lo(x)) {
                emit16(ctx, t1_ldr_reg(rnum(d), rnum(b), rnum(x), ins->width, ins->is_signed));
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
                if (!is_lo(b)) emit16(ctx, t1_mov_any(rnum(lb), rnum(b)));
                if (!is_lo(x) && x != b) emit16(ctx, t1_mov_any(rnum(lx), rnum(x)));
                emit16(ctx, t1_ldr_reg(rnum(ld), rnum(lb), rnum(lx), ins->width, ins->is_signed));
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return true;
        }

        case MI_T2_ST_IDX: {
            MPReg s = resolve_hi_alias(ctx, ins->ops[0].u.preg);
            MPReg b = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg x = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            if (is_lo(s) && is_lo(b) && is_lo(x)) {
                emit16(ctx, t1_str_reg(rnum(s), rnum(b), rnum(x), ins->width));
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
                if (!is_lo(s)) emit16(ctx, t1_mov_any(rnum(ls), rnum(s)));
                if (!is_lo(b) && b != s) emit16(ctx, t1_mov_any(rnum(lb), rnum(b)));
                if (!is_lo(x) && x != s && x != b) emit16(ctx, t1_mov_any(rnum(lx), rnum(x)));
                emit16(ctx, t1_str_reg(rnum(ls), rnum(lb), rnum(lx), ins->width));
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return true;
        }

        case MI_T2_PUSH: {
            inv_cache(ctx);
            uint32_t mask    = (uint32_t)ins->ops[0].u.imm;
            uint32_t lo_mask = mask & ((1u << 14u) | 0xFFu);
            uint32_t hi_mask = mask & 0x0F00u;
            if (lo_mask != 0u) emit_push_mask(ctx, lo_mask);
            for (uint32_t r = 11u; r >= 8u; --r) {
                if ((hi_mask & (1u << r)) != 0u) {
                    emit16(ctx, t1_mov_any(7u, r));
                    emit_push_mask(ctx, 1u << 7u);
                }
            }
            inv_flags(ctx);
            return true;
        }

        case MI_T2_POP: {
            inv_cache(ctx);
            uint32_t mask    = (uint32_t)ins->ops[0].u.imm;
            uint32_t hi_mask = mask & 0x0F00u;
            bool     pop_lr  = (mask & (1u << 14u)) != 0u;
            bool     pop_pc  = (mask & (1u << 15u)) != 0u;

            for (uint32_t r = 8u; r <= 11u; ++r) {
                if ((hi_mask & (1u << r)) != 0u) {
                    emit_pop_mask(ctx, 1u << 7u);
                    emit16(ctx, t1_mov_any(r, 7u));
                }
            }
            if (!pop_lr) {
                uint32_t lo_mask = (mask & 0xFFu) | (pop_pc ? (1u << 15u) : 0u);
                if (lo_mask != 0u) emit_pop_mask(ctx, lo_mask);
            } else {
                uint32_t r06_mask = mask & 0x7Fu;
                if (r06_mask != 0u) emit_pop_mask(ctx, r06_mask);
                if ((mask & (1u << 7u)) != 0u) {
                    emit16(ctx, t1_ldr_sp(7u, 4u));
                    emit16(ctx, t1_mov_any(14u, 7u));
                    emit_pop_mask(ctx, 1u << 7u);
                    emit16(ctx, t1_add_sp_imm7(4u));
                } else {
                    emit_push_mask(ctx, 1u << 7u);
                    emit16(ctx, t1_ldr_sp(7u, 4u));
                    emit16(ctx, t1_mov_any(14u, 7u));
                    emit_pop_mask(ctx, 1u << 7u);
                    emit16(ctx, t1_add_sp_imm7(4u));
                }
            }
            if (pop_pc && !pop_lr) {
                maybe_flush_ltorg(ctx, true);
            }
            inv_flags(ctx);
            return true;
        }

        case MI_T2_ADJ_SP:
            emit_adj_sp(ctx, ins->ops[0].u.imm);
            return true;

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
                if (!is_lo(a)) emit16(ctx, t1_mov_any(rnum(la), rnum(a)));
                if (b_is_reg && !is_lo(b) && b != a) emit16(ctx, t1_mov_any(rnum(lb), rnum(b)));
                if (!b_is_reg) {
                    if (imm <= 7u) {
                        emit16(ctx, is_add ? t1_adds_imm3(rnum(ld), rnum(la), imm)
                                           : t1_subs_imm3(rnum(ld), rnum(la), imm));
                    } else {
                        if (ld != la) emit16(ctx, t1_mov_any(rnum(ld), rnum(la)));
                        emit16(ctx, is_add ? t1_adds_imm8(rnum(ld), imm)
                                           : t1_subs_imm8(rnum(ld), imm));
                    }
                } else {
                    emit16(ctx, is_add ? t1_adds_rrr(rnum(ld), rnum(la), rnum(lb))
                                       : t1_subs_rrr(rnum(ld), rnum(la), rnum(lb)));
                }
                if (!is_lo(d)) emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (save != 0u) emit_pop_mask(ctx, save);

                bool np_ov = false;
                MPReg ldov = is_lo(dov) ? dov : pick_scratch_lo(ctx, reg_bit(d) | reg_bit(dov), &np_ov);
                if (!is_lo(dov) && np_ov) emit_push_mask(ctx, reg_bit(ldov));
                if (!ins->is_signed) {
                    emit16(ctx, t1_sbcs(rnum(ldov), rnum(ldov)));
                    emit16(ctx, is_add ? t1_adds_imm8(rnum(ldov), 1u)
                                       : t1_rsbs_0(rnum(ldov), rnum(ldov)));
                } else {
                    uint64_t bt_pos = cur_pos(ctx);
                    emit16(ctx, t1_bcc(MCOND_VS, 0));
                    emit16(ctx, t1_movs_imm(rnum(ldov), 0u));
                    uint64_t be_pos = cur_pos(ctx);
                    emit16(ctx, t1_b(0));
                    patch_b8(ctx, bt_pos, cur_pos(ctx));
                    emit16(ctx, t1_movs_imm(rnum(ldov), 1u));
                    patch_b11(ctx, be_pos, cur_pos(ctx));
                }
                if (!is_lo(dov)) {
                    emit16(ctx, t1_mov_any(rnum(dov), rnum(ldov)));
                    if (np_ov) emit_pop_mask(ctx, reg_bit(ldov));
                }
                inv_flags(ctx);
                return true;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                inv_cache(ctx);
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg;
                bool blo_is_reg = (ins->ops[3].kind == MOP_PREG);
                MPReg blo = blo_is_reg ? ins->ops[3].u.preg : MREG_NONE;
                MPReg ahi = ins->ops[4].u.preg;
                bool bhi_is_reg = (ins->ops[5].kind == MOP_PREG);
                MPReg bhi = bhi_is_reg ? ins->ops[5].u.preg : MREG_NONE;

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
                if (!is_lo(alo)) emit16(ctx, t1_mov_any(rnum(lalo), rnum(alo)));
                if (blo_is_reg && !is_lo(blo)) emit16(ctx, t1_mov_any(rnum(lblo), rnum(blo)));
                if (!blo_is_reg) {
                    uint32_t imm = (uint32_t)ins->ops[3].u.imm;
                    emit16(ctx, is_add ? t1_adds_imm3(rnum(ldlo), rnum(lalo), imm)
                                       : t1_subs_imm3(rnum(ldlo), rnum(lalo), imm));
                } else {
                    emit16(ctx, is_add ? t1_adds_rrr(rnum(ldlo), rnum(lalo), rnum(lblo))
                                       : t1_subs_rrr(rnum(ldlo), rnum(lalo), rnum(lblo)));
                }
                if (!is_lo(dlo)) emit16(ctx, t1_mov_any(rnum(dlo), rnum(ldlo)));
                if (save1 != 0u) emit_pop_mask(ctx, save1);

                if (bhi_is_reg && is_lo(dhi) && is_lo(ahi) && is_lo(bhi)) {
                    if (dhi == ahi) {
                        emit16(ctx, is_add ? t1_adcs(rnum(dhi), rnum(bhi))
                                           : t1_sbcs(rnum(dhi), rnum(bhi)));
                    } else if (is_add && dhi == bhi) {
                        emit16(ctx, t1_adcs(rnum(dhi), rnum(ahi)));
                    } else if (dhi != bhi) {
                        emit16(ctx, t1_mov_any(rnum(dhi), rnum(ahi)));
                        emit16(ctx, is_add ? t1_adcs(rnum(dhi), rnum(bhi))
                                           : t1_sbcs(rnum(dhi), rnum(bhi)));
                    } else {
                        uint32_t avoid2 = reg_bit(dlo) | reg_bit(dhi) | reg_bit(ahi) | reg_bit(bhi);
                        bool np = false;
                        MPReg lb = pick_scratch_lo(ctx, avoid2, &np);
                        if (np) emit_push_mask(ctx, reg_bit(lb));
                        emit16(ctx, t1_mov_any(rnum(lb), rnum(bhi)));
                        emit16(ctx, t1_mov_any(rnum(dhi), rnum(ahi)));
                        emit16(ctx, is_add ? t1_adcs(rnum(dhi), rnum(lb))
                                           : t1_sbcs(rnum(dhi), rnum(lb)));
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
                        emit16(ctx, t1_movs_imm(rnum(lbhi), (uint32_t)ins->ops[5].u.imm));
                    } else if (lbhi != bhi) {
                        emit16(ctx, t1_mov_any(rnum(lbhi), rnum(bhi)));
                    }
                    if (ldhi != ahi) emit16(ctx, t1_mov_any(rnum(ldhi), rnum(ahi)));
                    emit16(ctx, is_add ? t1_adcs(rnum(ldhi), rnum(lbhi))
                                       : t1_sbcs(rnum(ldhi), rnum(lbhi)));
                    if (!is_lo(dhi)) emit16(ctx, t1_mov_any(rnum(dhi), rnum(ldhi)));
                    if (save2 != 0u) emit_pop_mask(ctx, save2);
                }
                inv_flags(ctx);
                return true;
            }
            emit_binop_rr(ctx, is_add ? T1_ALU_ADD : T1_ALU_SUB, true, is_add,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;
        }

        case MI_T2_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return true;

        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            if (is_lo(d) && is_lo(s)) {
                emit16(ctx, t1_rsbs_0(rnum(d), rnum(s)));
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
                if (!is_lo(s)) emit16(ctx, t1_mov_any(rnum(ls), rnum(s)));
                emit16(ctx, t1_rsbs_0(rnum(ld), rnum(ls)));
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                inv_flags(ctx);
            }
            return true;
        }

        case MI_T2_MUL:
            emit_binop_rr(ctx, T1_ALU_MUL, false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_DIV: {
            uint32_t rd = rnum(ins->ops[0].u.preg);
            uint32_t rn = rnum(ins->ops[1].u.preg);
            uint32_t rm = rnum(ins->ops[2].u.preg);
            uint16_t op = ins->is_signed ? 0xFB90u : 0xFBB0u;
            emit32_t1(ctx, (uint16_t)(op | rn), (uint16_t)(0xF0F0u | (rd << 8u) | rm));
            inv_cache_reg(ctx, ins->ops[0].u.preg);
            if (ctx->last_z_reg == ins->ops[0].u.preg) inv_flags(ctx);
            return true;
        }

        case MI_T2_AND:
            if (ins->aux_lane2 == 1u) {
                emit_binop_rr(ctx, T1_ALU_BIC, false, false,
                              ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            } else {
                emit_binop_rr(ctx, T1_ALU_AND, false, true,
                              ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            }
            return true;

        case MI_T2_OR:
            emit_binop_rr(ctx, T1_ALU_ORR, false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_XOR:
            emit_binop_rr(ctx, T1_ALU_EOR, false, true,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (is_lo(d) && is_lo(s)) {
                if (ins->op == MI_T2_ANDI && imm == 0xFFu) {
                    emit16(ctx, t1_uxtb(rnum(d), rnum(s)));
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                    return true;
                }
                if (ins->op == MI_T2_ANDI && imm == 0xFFFFu) {
                    emit16(ctx, t1_uxth(rnum(d), rnum(s)));
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                    return true;
                }
                if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                    emit16(ctx, t1_mvns(rnum(d), rnum(s)));
                    inv_cache_reg(ctx, d);
                    set_z_flag(ctx, d, true);
                    return true;
                }
                if (ins->op == MI_T2_ANDI && imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u, v = imm;
                    while (v != 0u) { w++; v >>= 1u; }
                    uint32_t sh = 32u - w;
                    emit16(ctx, t1_lsls_imm(rnum(d), rnum(s), sh));
                    emit16(ctx, t1_lsrs_imm(rnum(d), rnum(d), sh));
                    inv_cache_reg(ctx, d);
                    set_z_flag(ctx, d, true);
                    return true;
                }
            }
            T1AluOp aop = (ins->op == MI_T2_ANDI) ? T1_ALU_AND
                        : (ins->op == MI_T2_ORI)  ? T1_ALU_ORR : T1_ALU_EOR;
            if (is_lo(d) && is_lo(s) && d != s) {
                emit_li32_lo(ctx, d, imm);
                emit16(ctx, t1_alu2(aop, rnum(d), rnum(s)));
                set_z_flag(ctx, d, true);
                return true;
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
            if (!is_lo(s)) emit16(ctx, t1_mov_any(rnum(ls), rnum(s)));
            emit_li32_lo(ctx, ti, imm);
            emit_alu2_lo(ctx, aop, true, ld, ls, ti);
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                inv_flags(ctx);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return true;
        }

        case MI_T2_SHL:
            emit_binop_rr(ctx, T1_ALU_LSL, false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_LSR:
            emit_binop_rr(ctx, ins->aux_id == 1u ? T1_ALU_ROR : T1_ALU_LSR, false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_ASR:
            emit_binop_rr(ctx, T1_ALU_ASR, false, false,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            if (sh == 0u) {
                if (d != s) {
                    emit16(ctx, t1_mov_any(rnum(d), rnum(s)));
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return true;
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
                    emit16(ctx, t1_mov_any(rnum(ld), rnum(s)));
                }
                emit16(ctx, t1_movs_imm(rnum(tc), sh));
                emit16(ctx, t1_alu2(T1_ALU_ROR, rnum(ld), rnum(tc)));
                inv_cache_reg(ctx, d);
                if (!is_lo(d)) {
                    emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                    if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                    inv_flags(ctx);
                } else {
                    set_z_flag(ctx, ld, true);
                }
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
                return true;
            }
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
            if (!is_lo(s)) emit16(ctx, t1_mov_any(rnum(ls), rnum(s)));
            if (ins->op == MI_T2_SHLI)      emit16(ctx, t1_lsls_imm(rnum(ld), rnum(ls), sh));
            else if (ins->op == MI_T2_LSRI) emit16(ctx, t1_lsrs_imm(rnum(ld), rnum(ls), sh));
            else                            emit16(ctx, t1_asrs_imm(rnum(ld), rnum(ls), sh));
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
                inv_flags(ctx);
            } else {
                set_z_flag(ctx, ld, true);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            return true;
        }

        case MI_T2_EXT: {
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
            if (!is_lo(s)) emit16(ctx, t1_mov_any(rnum(ls), rnum(s)));
            if (ins->width == 1u) {
                emit16(ctx, ins->is_signed ? t1_sxtb(rnum(ld), rnum(ls))
                                           : t1_uxtb(rnum(ld), rnum(ls)));
            } else {
                emit16(ctx, ins->is_signed ? t1_sxth(rnum(ld), rnum(ls))
                                           : t1_uxth(rnum(ld), rnum(ls)));
            }
            inv_cache_reg(ctx, d);
            if (!is_lo(d)) {
                emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (save_mask == 0u) set_hi_alias(ctx, d, ld);
            }
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            if (ctx->last_z_reg == d || ctx->last_z_reg == ld) inv_flags(ctx);
            return true;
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
                bool swap_ab = (cc == MCOND_HI || cc == MCOND_LS);
                bool want_borrow = (cc == MCOND_CC || cc == MCOND_HI);
                emit16(ctx, t1_cmp_rr(rnum(swap_ab ? b : a), rnum(swap_ab ? a : b)));
                emit16(ctx, t1_sbcs(rnum(ld), rnum(ld)));
                emit16(ctx, want_borrow ? t1_rsbs_0(rnum(ld), rnum(ld)) : t1_adds_imm8(rnum(ld), 1u));
            } else if (ld != a && ld != b) {
                emit16(ctx, t1_movs_imm(rnum(ld), 1u));
                emit16(ctx, t1_cmp_rr(rnum(a), rnum(b)));
                uint64_t bt_pos = cur_pos(ctx);
                emit16(ctx, t1_bcc(cc, 0));
                emit16(ctx, t1_movs_imm(rnum(ld), 0u));
                patch_b8(ctx, bt_pos, cur_pos(ctx));
                flags_match_ld = false;
            } else {
                emit16(ctx, t1_cmp_rr(rnum(a), rnum(b)));
                uint64_t bt_pos = cur_pos(ctx);
                emit16(ctx, t1_bcc(cc, 0));
                emit16(ctx, t1_movs_imm(rnum(ld), 0u));
                uint64_t be_pos = cur_pos(ctx);
                emit16(ctx, t1_b(0));
                patch_b8(ctx, bt_pos, cur_pos(ctx));
                emit16(ctx, t1_movs_imm(rnum(ld), 1u));
                patch_b11(ctx, be_pos, cur_pos(ctx));
            }
            if (!is_lo(d)) {
                emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (np) emit_pop_mask(ctx, reg_bit(ld));
                inv_flags(ctx);
            } else if (flags_match_ld) {
                set_z_flag(ctx, ld, true);
            } else {
                inv_flags(ctx);
            }
            return true;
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
                if (cc == MCOND_EQ && ld != a) {
                    emit16(ctx, t1_rsbs_0(rnum(ld), rnum(a)));
                    emit16(ctx, t1_adcs(rnum(ld), rnum(a)));
                } else {
                    emit16(ctx, t1_subs_imm3(rnum(ld), rnum(a), 1u));
                    emit16(ctx, t1_sbcs(rnum(ld), rnum(ld)));
                    emit16(ctx, (cc == MCOND_EQ) ? t1_rsbs_0(rnum(ld), rnum(ld))
                                                 : t1_adds_imm8(rnum(ld), 1u));
                }
            } else if (cc == MCOND_CC || cc == MCOND_CS) {
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                emit16(ctx, t1_sbcs(rnum(ld), rnum(ld)));
                emit16(ctx, (cc == MCOND_CC) ? t1_rsbs_0(rnum(ld), rnum(ld))
                                             : t1_adds_imm8(rnum(ld), 1u));
            } else if (ld != a) {
                emit16(ctx, t1_movs_imm(rnum(ld), 1u));
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                uint64_t bt_pos = cur_pos(ctx);
                emit16(ctx, t1_bcc(cc, 0));
                emit16(ctx, t1_movs_imm(rnum(ld), 0u));
                patch_b8(ctx, bt_pos, cur_pos(ctx));
                flags_match_ld = false;
            } else {
                emit_t1_cmp_imm(ctx, a, imm, reg_bit(ld));
                uint64_t bt_pos = cur_pos(ctx);
                emit16(ctx, t1_bcc(cc, 0));
                emit16(ctx, t1_movs_imm(rnum(ld), 0u));
                uint64_t be_pos = cur_pos(ctx);
                emit16(ctx, t1_b(0));
                patch_b8(ctx, bt_pos, cur_pos(ctx));
                emit16(ctx, t1_movs_imm(rnum(ld), 1u));
                patch_b11(ctx, be_pos, cur_pos(ctx));
            }
            if (!is_lo(d)) {
                emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
                if (np) emit_pop_mask(ctx, reg_bit(ld));
                inv_flags(ctx);
            } else if (flags_match_ld) {
                set_z_flag(ctx, ld, true);
            } else {
                inv_flags(ctx);
            }
            return true;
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
                    emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return true;
            }
            inv_cache(ctx);
            bool d_free_cmp = is_clobberable_lo(ctx, d) && d != a && d != tv && d != fv &&
                              (rhs_op.kind != MOP_PREG || d != rhs_op.u.preg);
            uint32_t saved_live = ctx->cur_live_after;
            uint32_t extra_av = reg_bit(tv) | reg_bit(fv) | (d_free_cmp ? 0u : reg_bit(d));
            if (d_free_cmp) ctx->cur_live_after &= ~reg_bit(d);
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
                emit16(ctx, t1_cmp_rr(rnum(a), rnum(rhs_op.u.preg)));
                inv_flags(ctx);
            }
            ctx->cur_live_after = saved_live;
            MCond inv = pir_asm_invert_cond(cc);
            if (d == fv) {
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(inv, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            } else if (d == tv) {
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(cc, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(fv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            } else {
                /* mov d, fv (0x4600) preserves APSR flags; d != tv && d != fv */
                emit16(ctx, t1_mov_any(rnum(d), rnum(fv)));
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(inv, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            }
            inv_flags(ctx);
            return true;
        }

        case MI_T2_SELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg c  = resolve_hi_alias(ctx, ins->ops[1].u.preg);
            MPReg tv = resolve_hi_alias(ctx, ins->ops[2].u.preg);
            MPReg fv = resolve_hi_alias(ctx, ins->ops[3].u.preg);
            if (tv == fv) {
                if (d != tv) {
                    emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                    inv_cache_reg(ctx, d);
                    if (ctx->last_z_reg == d) inv_flags(ctx);
                }
                return true;
            }
            inv_cache(ctx);
            if (is_lo(c)) {
                if (c != ctx->last_z_reg) {
                    emit16(ctx, t1_cmp_imm(rnum(c), 0u));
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
                emit16(ctx, t1_mov_any(rnum(t), rnum(c)));
                emit16(ctx, t1_cmp_imm(rnum(t), 0u));
                if (np) emit_pop_mask(ctx, reg_bit(t));
            }
            if (d == fv) {
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(MCOND_EQ, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            } else if (d == tv) {
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(MCOND_NE, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(fv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            } else {
                /* mov d, fv (0x4600) preserves APSR flags; d != tv && d != fv */
                emit16(ctx, t1_mov_any(rnum(d), rnum(fv)));
                uint64_t bp = cur_pos(ctx);
                emit16(ctx, t1_bcc(MCOND_EQ, 0));
                emit16(ctx, t1_mov_any(rnum(d), rnum(tv)));
                patch_b8(ctx, bp, cur_pos(ctx));
            }
            inv_flags(ctx);
            return true;
        }

        case MI_T2_DMB:
            emit_dmb_sy(ctx);
            return true;

        case MI_T2_ATOMIC_LD:
            if (pir_arm_has_lda_stl(ctx->base.target)) {
                uint32_t rt = rnum(ins->ops[0].u.preg), rn = rnum(ins->ops[1].u.preg);
                uint16_t sub = (ins->width == 1u) ? 0x0F8Fu : (ins->width == 2u) ? 0x0F9Fu : 0x0FAFu;
                emit32_t1(ctx, (uint16_t)(0xE8D0u | rn), (uint16_t)((rt << 12u) | sub));
                inv_cache_reg(ctx, ins->ops[0].u.preg);
                if (ctx->last_z_reg == ins->ops[0].u.preg) inv_flags(ctx);
                return true;
            }
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width, false);
            emit_dmb_sy(ctx);
            return true;

        case MI_T2_ATOMIC_ST:
            if (pir_arm_has_lda_stl(ctx->base.target)) {
                uint32_t rt = rnum(ins->ops[0].u.preg), rn = rnum(ins->ops[1].u.preg);
                uint16_t sub = (ins->width == 1u) ? 0x0F8Fu : (ins->width == 2u) ? 0x0F9Fu : 0x0FAFu;
                emit32_t1(ctx, (uint16_t)(0xE8C0u | rn), (uint16_t)((rt << 12u) | sub));
                return true;
            }
            emit_dmb_sy(ctx);
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, ins->width);
            emit_dmb_sy(ctx);
            return true;

        case MI_T2_ATOMIC_RMW: {
            inv_cache(ctx);
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            uint32_t avoid = reg_bit(d) | reg_bit(p) | reg_bit(v);
            bool np0 = false, np1 = false;
            MPReg t_pm = pick_scratch_lo(ctx, avoid, &np0); avoid |= reg_bit(t_pm);
            MPReg t_nv = pick_scratch_lo(ctx, avoid, &np1);
            uint32_t sm = (np0 ? reg_bit(t_pm) : 0u) | (np1 ? reg_bit(t_nv) : 0u);
            if (sm != 0u) emit_push_mask(ctx, sm);
            emit_mrs_primask(ctx, rnum(t_pm));
            emit_cpsid_i(ctx);
            emit_dmb_sy(ctx);
            emit_ld_lo(ctx, d, p, 0, ins->width, false);
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG:
                    emit16(ctx, t1_mov_any(rnum(t_nv), rnum(v)));
                    break;
                case PIR_RMW_ADD:
                    emit16(ctx, t1_adds_rrr(rnum(t_nv), rnum(d), rnum(v)));
                    break;
                case PIR_RMW_SUB:
                    emit16(ctx, t1_subs_rrr(rnum(t_nv), rnum(d), rnum(v)));
                    break;
                case PIR_RMW_AND:
                    emit_alu2_lo(ctx, T1_ALU_AND, true, t_nv, d, v);
                    break;
                case PIR_RMW_OR:
                    emit_alu2_lo(ctx, T1_ALU_ORR, true, t_nv, d, v);
                    break;
                case PIR_RMW_XOR:
                    emit_alu2_lo(ctx, T1_ALU_EOR, true, t_nv, d, v);
                    break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
                    break;
            }
            emit_st_lo(ctx, t_nv, p, 0, ins->width);
            emit_dmb_sy(ctx);
            emit_msr_primask(ctx, rnum(t_pm));
            if (sm != 0u) emit_pop_mask(ctx, sm);
            inv_flags(ctx);
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            inv_cache(ctx);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t avoid = reg_bit(d_old) | reg_bit(d_ok) | reg_bit(p) | reg_bit(exp) | reg_bit(des);
            bool np = false;
            MPReg t_pm = pick_scratch_lo(ctx, avoid, &np);
            if (np) emit_push_mask(ctx, reg_bit(t_pm));
            emit_mrs_primask(ctx, rnum(t_pm));
            emit_cpsid_i(ctx);
            emit_dmb_sy(ctx);
            emit_ld_lo(ctx, d_old, p, 0, ins->width, false);
            emit16(ctx, t1_cmp_rr(rnum(d_old), rnum(exp)));
            uint64_t bf = cur_pos(ctx);
            emit16(ctx, t1_bcc(MCOND_NE, 0));
            emit_st_lo(ctx, des, p, 0, ins->width);
            emit16(ctx, t1_movs_imm(rnum(d_ok), 1u));
            uint64_t be = cur_pos(ctx);
            emit16(ctx, t1_b(0));
            patch_b8(ctx, bf, cur_pos(ctx));
            emit16(ctx, t1_movs_imm(rnum(d_ok), 0u));
            patch_b11(ctx, be, cur_pos(ctx));
            emit_dmb_sy(ctx);
            emit_msr_primask(ctx, rnum(t_pm));
            if (np) emit_pop_mask(ctx, reg_bit(t_pm));
            inv_flags(ctx);
            return true;
        }

        case MI_T2_B:
            emit_branch_blk(ctx, ins->ops[0].u.block_id);
            maybe_flush_ltorg(ctx, true);
            return true;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            emit_cond_cmp(ctx, ins, &cc);
            emit_cond_branch_blk(ctx, cc, ins->ops[3].u.block_id);
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MPReg r = resolve_hi_alias(ctx, ins->ops[0].u.preg);
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            if (pir_arm_has_movw_movt(ctx->base.target) && ctx->relax_level == 0u &&
                (!ctx->blk_relax_b8 || !ctx->blk_relax_b8[ctx->cur_blk]) && is_lo(r) &&
                tb > ctx->cur_blk && est_branch_dist(ctx, tb) <= 100u) {
                uint64_t pos = cur_pos(ctx);
                uint16_t base = (ins->op == MI_T2_BR_NZ) ? 0xB900u : 0xB100u;
                emit16(ctx, (uint16_t)(base | (rnum(r) & 7u)));
                add_fixup(ctx, T1_FIX_CBZ, ctx->cur_sec, pos, tb, 0);
                return true;
            }
            MCond cc = MCOND_EQ;
            emit_cond_cmp(ctx, ins, &cc);
            emit_cond_branch_blk(ctx, cc, ins->ops[1].u.block_id);
            return true;
        }

        case MI_T2_CALL: {
            inv_cache(ctx);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            emit_bl_sym(ctx, sym);
            inv_flags(ctx);
            return true;
        }

        case MI_T2_CALL_IND:
            inv_cache(ctx);
            emit16(ctx, t1_blx(rnum(ins->ops[0].u.preg)));
            inv_flags(ctx);
            return true;

        case MI_T2_SWITCH_TBL: {
            inv_cache(ctx);
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            bool np0 = false, np1 = false;
            MPReg t0 = is_dead_clobberable_lo(ctx, idx)
                       ? idx
                       : pick_scratch_lo(ctx, reg_bit(idx), &np0);
            MPReg t1 = pick_scratch_lo(ctx, reg_bit(idx) | reg_bit(t0), &np1);
            uint32_t save_mask = (np0 ? reg_bit(t0) : 0u) | (np1 ? reg_bit(t1) : 0u);

            if (save_mask != 0u) emit_push_mask(ctx, save_mask);
            if (t0 != idx) emit16(ctx, t1_mov_any(rnum(t0), rnum(idx)));
            if (jt->num_entries <= 255u) {
                emit16(ctx, t1_cmp_imm(rnum(t0), jt->num_entries));
            } else {
                emit_li32_lo(ctx, t1, jt->num_entries);
                emit16(ctx, t1_cmp_rr(rnum(t0), rnum(t1)));
            }
            uint64_t blo_pos = cur_pos(ctx);
            emit16(ctx, t1_bcc(MCOND_CC, 0)); /* blo swin */
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            emit_branch_blk(ctx, jt->default_blk);
            if (!patch_b8(ctx, blo_pos, cur_pos(ctx))) {
                ctx->encode_err = true;
            }
            uint32_t jt_lit_idx = emit_ldr_lit_jt(ctx, t1);
            emit16(ctx, t1_lsls_imm(rnum(t0), rnum(t0), 2u));
            emit16(ctx, t1_ldr_reg(rnum(t0), rnum(t1), rnum(t0), 4u, false));
            emit16(ctx, t1_mov_any(12u, rnum(t0)));
            if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            emit16(ctx, t1_bx(12u));

            /* Flush pending literal pool immediately after bx r12; grab jt_lit_idx word pos */
            flush_ltorg(ctx, true);
            uint64_t jt_word_pos = ctx->lit_ents[jt_lit_idx].emitted_pos;
            pir_obj_sec_align(ctx->base.obj, ctx->cur_sec, 4u);
            uint64_t jt_pos = cur_pos(ctx);
            add_fixup(ctx, T1_FIX_WORD_OFF, ctx->cur_sec, jt_word_pos, 0u,
                      (int64_t)(jt_pos - ctx->fn_start));
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                add_fixup(ctx, T1_FIX_WORD_BLK, ctx->cur_sec, ep,
                          redir_blk(ctx, jt->targets[k]), 0);
            }
            inv_flags(ctx);
            return true;
        }

        case MI_T2_RET:
            inv_cache(ctx);
            emit16(ctx, t1_bx(14u)); /* bx lr */
            maybe_flush_ltorg(ctx, true);
            inv_flags(ctx);
            return true;

        case MI_T2_TRAP: {
            inv_cache(ctx);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, "__pir_t2_trap", false);
            emit_bl_sym(ctx, sym);
            maybe_flush_ltorg(ctx, true);
            inv_flags(ctx);
            return true;
        }

        default:
            return false;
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

static void t1_apply_range_after(T1EncCtx *ctx, const MInst *ins,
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

            /* Exact edge refinement when block ends cleanly with [cond_br, B]. */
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

static bool t1_try_emit_phi_backedge(T1EncCtx *ctx, const MFunc *mf,
                                     const MBlock *blk, uint32_t b, uint32_t next_live,
                                     const uint64_t *live_in, uint32_t j, uint32_t nxt,
                                     uint8_t *skip) {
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
    bool invert_br      = true; /* true: b<!cc> loop_blk; false: b<cc> loop_blk */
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

    /* Check Polarity 1 (b<cc> exit; [edge:] mov*1..4; b loop), then fall back to
     * Polarity 2 (b<cc> edge_blk; b exit_blk where edge_blk is mov*1..4; b loop). */
    bool matched = false;
    uint32_t dst_mask = 0u, use_mask = 0u, p = 0u, loop_blk = UINT32_MAX;
    for (int pol = 0; pol < 2 && !matched; ++pol) {
        if (pol == 1) {
            /* Symmetric polarity: conditional branch targets the phi-copy trampoline! */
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

    ctx->cur_live_after |= use_mask | dst_mask;
    MCond cc = MCOND_EQ;
    emit_cond_cmp(ctx, ins, &cc);
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_blk->insts.data[q].op == MI_NOP) continue;
        const MInst *ci = &copy_blk->insts.data[q];
        MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
        if (d != s) {
            emit16(ctx, t1_mov_any(rnum(d), rnum(s)));
        }
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    emit_cond_branch_blk(ctx, invert_br ? pir_asm_invert_cond(cc) : cc, loop_blk);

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
        emit_branch_blk(ctx, exit_blk);
    }
    maybe_flush_ltorg(ctx, exit_blk != fall_blk);
    return true;
}

/* =========================================================================
 * PirCodeEmitter Callbacks
 * ========================================================================= */

static bool t1_emit_function_pass(T1EncCtx *ctx, const MFunc *mf,
                                  const uint64_t *live_in, uint64_t ret_live,
                                  const uint16_t *u8_in, const uint16_t *u16_in,
                                  const uint16_t *nz_in, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    bool ok = true;

    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && ctx->blk_skip && ctx->blk_skip[b]) continue;
        ctx->cur_blk = b;
        inv_flags(ctx);
        inv_cache(ctx);
        ctx->val_u8         = u8_in[b];
        ctx->val_u16        = u16_in[b];
        ctx->val_nz         = nz_in[b];
        ctx->fp_sp_valid    = (b > 0u) && ctx->has_fixed_fp;
        ctx->cur_sp_from_fp = ctx->fp_sp_valid ? -(int64_t)mf->local_frame_size : 0;

        actual_blk_off[b] = cur_pos(ctx);

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_live = b + 1u;
        while (next_live < nb && ctx->blk_skip && ctx->blk_skip[next_live]) next_live++;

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

        for (uint32_t j = 0u; j < ninst && ok; ++j) {
            if (skip[j]) continue;

            /* Ensure pending literal pool never approaches 1020-byte LDR limit (b skip preserves flags) */
            maybe_flush_ltorg(ctx, false);

            const MInst *ins = &blk->insts.data[j];
            ctx->cur_live_after = live_after[j];

            if (b == 0u && ctx->has_fixed_fp && !ctx->fp_sp_valid &&
                ins->op == MI_T2_MOV && ins->ops[0].u.preg == T2_FP_REG &&
                ins->ops[1].u.preg == T2_SP) {
                ok = encode_inst(ctx, mf, ins);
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
                ok = encode_inst(ctx, mf, ins);
                ctx->cur_sp_from_fp += ins->ops[0].u.imm;
                continue;
            }

            /* 1. Dead pure instruction elimination */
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

            /* 2. Fallthrough elimination for final unconditional branch */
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
                        if (!is_lo(a)) emit16(ctx, t1_mov_any(rnum(la), rnum(a)));
                        if (b_is_reg && !is_lo(b_reg) && b_reg != a) emit16(ctx, t1_mov_any(rnum(lb), rnum(b_reg)));
                        if (!b_is_reg) {
                            if (imm <= 7u) {
                                emit16(ctx, is_add ? t1_adds_imm3(rnum(ld), rnum(la), imm)
                                                   : t1_subs_imm3(rnum(ld), rnum(la), imm));
                            } else {
                                if (ld != la) emit16(ctx, t1_mov_any(rnum(ld), rnum(la)));
                                emit16(ctx, is_add ? t1_adds_imm8(rnum(ld), imm)
                                                   : t1_subs_imm8(rnum(ld), imm));
                            }
                        } else {
                            emit16(ctx, is_add ? t1_adds_rrr(rnum(ld), rnum(la), rnum(lb))
                                               : t1_subs_rrr(rnum(ld), rnum(la), rnum(lb)));
                        }
                        if (!is_lo(d)) emit16(ctx, t1_mov_any(rnum(d), rnum(ld)));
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
                                    emit_cond_branch_blk(ctx, pir_asm_invert_cond(br_cc), t_false);
                                    if (t_true != next_live) {
                                        emit_branch_blk(ctx, t_true);
                                    }
                                    skip[scan]  = 1u;
                                    skip[nxt_b] = 1u;
                                    maybe_flush_ltorg(ctx, t_true != next_live);
                                    continue;
                                }
                            }
                        }
                        emit_cond_branch_blk(ctx, br_cc, t_true);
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
                    ok = encode_inst(ctx, mf, &cs);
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
                                ok = encode_inst(ctx, mf, ins);
                                t1_apply_range_after(ctx, ins, pre_u8, pre_u16, pre_nz);
                                maybe_flush_ltorg(ctx, false);
                                continue;
                            }
                        }
                    }
                }
            }

            /* 3. Post-increment peephole (5 insns) */
            if (j + 4u < ninst &&
                ins->op == MI_T2_EXT && !ins->is_signed && ins->width == 2u &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u] && !skip[j + 4u]) {
                const MInst *i1 = &blk->insts.data[j + 1u];
                const MInst *i2 = &blk->insts.data[j + 2u];
                const MInst *i3 = &blk->insts.data[j + 3u];
                const MInst *i4 = &blk->insts.data[j + 4u];
                MPReg r = ins->ops[0].u.preg;
                MPReg s = ins->ops[1].u.preg;
                if (is_lo(r) && is_lo(s) &&
                    i1->op == MI_T2_ADDI && i1->aux_id == 0u && i1->ops[0].u.preg == r && i1->ops[1].u.preg == r && i1->ops[2].u.imm == 1 &&
                    i2->op == MI_T2_MOV  && i2->ops[1].u.preg == r && i2->ops[0].u.preg != r &&
                    i3->op == MI_T2_ADDI && i3->aux_id == 0u && i3->ops[0].u.preg == r && i3->ops[1].u.preg == r && i3->ops[2].u.imm == -1 &&
                    i4->op == MI_T2_EXT  && !i4->is_signed && i4->width == 2u &&
                    i4->ops[0].u.preg == r && i4->ops[1].u.preg == r) {
                    MPReg s2 = i2->ops[0].u.preg;
                    ctx->cur_live_after = live_after[j + 4u];
                    emit16(ctx, t1_uxth(rnum(r), rnum(s)));
                    inv_cache_reg(ctx, r);
                    if (ctx->last_z_reg == r) inv_flags(ctx);
                    emit_add_imm32(ctx, s2, r, 1);
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = skip[j + 4u] = 1u;
                    continue;
                }
            }
            /* 3b. 4-insn post-inc peephole */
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
                    emit16(ctx, t1_uxth(rnum(r), rnum(s)));
                    emit16(ctx, t1_adds_imm3(rnum(s2), rnum(s), 1u));
                    inv_cache_reg(ctx, r);
                    inv_cache_reg(ctx, s2);
                    set_z_flag(ctx, s2, false);
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                    continue;
                }
            }

            /* 4. Bit-test select patterns (4a / 4b / 4c) */
            if (j + 2u < ninst) {
                bool matched_bit_sel = false;
                uint32_t mask = 0u;
                MPReg d = MREG_NONE, src = MREG_NONE;
                uint32_t li_idx = 0u;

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
                            uint32_t sh = 31u - bit;
                            bool np = false;
                            MPReg ts = pick_scratch_lo_with_live(ctx, reg_bit(d) | reg_bit(src), la_end, &np);
                            if (fv_imm == 0u && tv_imm <= 255u && !np) {
                                if (sh > 0u) {
                                    emit16(ctx, t1_lsls_imm(rnum(d), rnum(src), sh));
                                } else if (d != src) {
                                    emit16(ctx, t1_mov_any(rnum(d), rnum(src)));
                                }
                                emit16(ctx, t1_asrs_imm(rnum(d), rnum(d), 31u));
                                emit16(ctx, t1_movs_imm(rnum(ts), tv_imm));
                                emit16(ctx, t1_alu2(T1_ALU_AND, rnum(d), rnum(ts)));
                                set_z_flag(ctx, d, true);
                            } else {
                                if (sh > 0u) {
                                    emit16(ctx, t1_lsls_imm(rnum(d), rnum(src), sh));
                                } else {
                                    emit16(ctx, t1_cmp_imm(rnum(src), 0u));
                                }
                                uint64_t bf = cur_pos(ctx);
                                emit16(ctx, t1_bcc(MCOND_PL, 0));
                                emit_li32_lo(ctx, d, tv_imm);
                                uint64_t be = cur_pos(ctx);
                                emit16(ctx, t1_b(0));
                                patch_b8(ctx, bf, cur_pos(ctx));
                                emit_li32_lo(ctx, d, fv_imm);
                                patch_b11(ctx, be, cur_pos(ctx));
                                inv_flags(ctx);
                            }
                            for (uint32_t sk = j + 1u; sk <= li_idx + 2u; ++sk) skip[sk] = 1u;
                            continue;
                        }
                    }
                }
                /* 4c: 3-insn LI + LI + SELECT */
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
                        ctx->cur_live_after = live_after[j + 2u];
                        inv_cache(ctx);
                        if (sc != ctx->last_z_reg) {
                            emit16(ctx, t1_cmp_imm(rnum(sc), 0u));
                        }
                        uint64_t bf = cur_pos(ctx);
                        emit16(ctx, t1_bcc(MCOND_EQ, 0));
                        emit_li32_lo(ctx, sd, tv_imm);
                        uint64_t be = cur_pos(ctx);
                        emit16(ctx, t1_b(0));
                        patch_b8(ctx, bf, cur_pos(ctx));
                        emit_li32_lo(ctx, sd, fv_imm);
                        patch_b11(ctx, be, cur_pos(ctx));
                        inv_flags(ctx);
                        skip[j + 1u] = skip[j + 2u] = 1u;
                        continue;
                    }
                }
                /* 4d: 3-insn LI + LI + CMP_SELECT */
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
                                        emit16(ctx, t1_lsls_imm(rnum(sd), rnum(sa), sh));
                                    } else if (sd != sa) {
                                        emit16(ctx, t1_mov_any(rnum(sd), rnum(sa)));
                                    }
                                    emit16(ctx, t1_asrs_imm(rnum(sd), rnum(sd), 31u));
                                    emit16(ctx, t1_movs_imm(rnum(ts), tv_imm));
                                    emit16(ctx, t1_alu2(T1_ALU_AND, rnum(sd), rnum(ts)));
                                    set_z_flag(ctx, sd, true);
                                } else {
                                    if (sh > 0u) {
                                        emit16(ctx, t1_lsls_imm(rnum(sd), rnum(sa), sh));
                                    } else {
                                        emit16(ctx, t1_cmp_imm(rnum(sa), 0u));
                                    }
                                    uint64_t bf = cur_pos(ctx);
                                    emit16(ctx, t1_bcc(MCOND_PL, 0));
                                    emit_li32_lo(ctx, sd, tv_imm);
                                    uint64_t be = cur_pos(ctx);
                                    emit16(ctx, t1_b(0));
                                    patch_b8(ctx, bf, cur_pos(ctx));
                                    emit_li32_lo(ctx, sd, fv_imm);
                                    patch_b11(ctx, be, cur_pos(ctx));
                                    inv_flags(ctx);
                                }
                                skip[j + 1u] = skip[j + 2u] = 1u;
                                continue;
                            }
                        }
                        if (i3->aux_id2 == 1u) {
                            emit_t1_tst_op(ctx, sa, &i3->ops[2], reg_bit(sd), &cc);
                        } else if (i3->ops[2].kind == MOP_IMM) {
                            emit_t1_cmp_imm(ctx, sa, (uint32_t)i3->ops[2].u.imm, reg_bit(sd));
                        } else {
                            emit16(ctx, t1_cmp_rr(rnum(sa), rnum(i3->ops[2].u.preg)));
                        }
                        MCond inv = pir_asm_invert_cond(cc);
                        uint64_t bf = cur_pos(ctx);
                        emit16(ctx, t1_bcc(inv, 0));
                        emit_li32_lo(ctx, sd, tv_imm);
                        uint64_t be = cur_pos(ctx);
                        emit16(ctx, t1_b(0));
                        patch_b8(ctx, bf, cur_pos(ctx));
                        emit_li32_lo(ctx, sd, fv_imm);
                        patch_b11(ctx, be, cur_pos(ctx));
                        inv_flags(ctx);
                        skip[j + 1u] = skip[j + 2u] = 1u;
                        continue;
                    }
                }
            }

            /* 5. Predicated conditional ALU over SELECT / CMP_SELECT */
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
                        MCond cc = is_csel ? (MCond)sel->aux_id : MCOND_NE;
                        ctx->cur_live_after = live_after[j + 1u];
                        inv_cache(ctx);
                        if (is_csel) {
                            if (sel->aux_id2 == 1u) {
                                emit_t1_tst_op(ctx, c, &sel->ops[2], reg_bit(d) | reg_bit(other), &cc);
                            } else if (sel->ops[2].kind == MOP_IMM) {
                                uint32_t cim = (uint32_t)sel->ops[2].u.imm;
                                if (!(cim == 0u && c == ctx->last_z_reg && (cc == MCOND_EQ || cc == MCOND_NE))) {
                                    emit_t1_cmp_imm(ctx, c, cim, reg_bit(d) | reg_bit(other));
                                }
                            } else {
                                emit16(ctx, t1_cmp_rr(rnum(c), rnum(sel->ops[2].u.preg)));
                            }
                        } else if (c != ctx->last_z_reg) {
                            emit16(ctx, t1_cmp_imm(rnum(c), 0u));
                        }
                        MCond skip_cc = (d == fv) ? pir_asm_invert_cond(cc) : cc;
                        uint64_t bp = cur_pos(ctx);
                        emit16(ctx, t1_bcc(skip_cc, 0));
                        if (ins->op == MI_T2_ADD)      emit16(ctx, t1_adds_rrr(rnum(d), rnum(d), rnum(other)));
                        else if (ins->op == MI_T2_SUB) emit16(ctx, t1_subs_rrr(rnum(d), rnum(d), rnum(other)));
                        else if (ins->op == MI_T2_XOR) emit16(ctx, t1_alu2(T1_ALU_EOR, rnum(d), rnum(other)));
                        else if (ins->op == MI_T2_OR)  emit16(ctx, t1_alu2(T1_ALU_ORR, rnum(d), rnum(other)));
                        else if (is_bic)               emit16(ctx, t1_alu2(T1_ALU_BIC, rnum(d), rnum(other)));
                        else                           emit16(ctx, t1_alu2(T1_ALU_AND, rnum(d), rnum(other)));
                        patch_b8(ctx, bp, cur_pos(ctx));
                        inv_flags(ctx);
                        skip[j + 1u] = 1u;
                        continue;
                    }
                }
            }

            /* 6. High-reg (r10..r12) Producer -> Consumer Fusion */
            if (j + 1u < ninst && !skip[j + 1u]) {
                const MInst *nxt = &blk->insts.data[j + 1u];

                /* 6a */
                if (ins->op == MI_T2_MOV && !is_lo(ins->ops[0].u.preg) && is_lo(ins->ops[1].u.preg) &&
                    nxt->op == MI_T2_ST && nxt->ops[0].u.preg == ins->ops[0].u.preg &&
                    nxt->ops[1].u.preg != ins->ops[0].u.preg &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u) {
                    ctx->cur_live_after = live_after[j + 1u];
                    emit_store(ctx, ins->ops[1].u.preg, nxt->ops[1].u.preg, nxt->ops[2].u.imm, nxt->width);
                    skip[j + 1u] = 1u;
                    continue;
                }

                /* 6b */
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
                        ctx->cur_live_after = live_after[j + 1u] | reg_bit(t) | t1_inst_all_regs(nxt);
                        ok = encode_inst(ctx, mf, &f_ins);
                        ctx->cur_live_after = live_after[j + 1u];
                        emit_store(ctx, t, nxt->ops[1].u.preg, nxt->ops[2].u.imm, nxt->width);
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (nxt->width == 4u) {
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
                            emit_push_mask(ctx, reg_bit(t));
                            ctx->cur_live_after = 0xFFFFu;
                            ok = encode_inst(ctx, mf, &f_ins);
                            emit16(ctx, t1_str_sp(rnum(t), (uint32_t)(sd + 4)));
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
                        ok = encode_inst(ctx, mf, &f_ins);
                        inv_cache_reg(ctx, hi);
                        if (ok && hi_live) {
                            emit16(ctx, t1_mov_any(rnum(hi), rnum(lo_dst)));
                            set_hi_alias(ctx, hi, lo_dst);
                        }
                        skip[j + 1u] = 1u;
                        maybe_flush_ltorg(ctx, false);
                        continue;
                    }
                }

                /* 6d */
                if ((ins->op == MI_T2_LD || ins->op == MI_T2_LI || ins->op == MI_T2_SYM_ADDR) &&
                    !is_lo(ins->ops[0].u.preg) &&
                    (live_after[j + 1u] & reg_bit(ins->ops[0].u.preg)) == 0u &&
                    !((nxt->op == MI_T2_ADD || nxt->op == MI_T2_SUB) && nxt->aux_id == 8u) &&
                    t1_can_subst_hi_use(nxt, ins->ops[0].u.preg)) {
                    MPReg hi = ins->ops[0].u.preg;
                    if (ins->op == MI_T2_LI && nxt->op == MI_T2_TST_BR &&
                        nxt->ops[1].kind == MOP_PREG && nxt->ops[1].u.preg == hi &&
                        nxt->ops[0].u.preg != hi) {
                        MInst f_nxt = *nxt;
                        f_nxt.ops[1] = mop_imm(ins->ops[1].u.imm);
                        work[j + 1u] = f_nxt;
                        inv_cache_reg(ctx, hi);
                        continue;
                    }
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
                        ok = encode_inst(ctx, mf, &f_nxt);
                        skip[j + 1u] = 1u;
                        continue;
                    }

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
                        ctx->cur_live_after = live_after[j + 1u] | reg_bit(t) | t1_inst_all_regs(&f_nxt);
                        ok = encode_inst(ctx, mf, &f_ins);
                        t1_apply_range_after(ctx, &f_ins, pre_u8, pre_u16, pre_nz);
                        inv_cache_reg(ctx, hi);
                        uint8_t btgt = 0u;
                        if (ok && arm_is_cond_br(f_nxt.op, &btgt)) {
                            work[j + 1u] = f_nxt;
                            maybe_flush_ltorg(ctx, false);
                            continue;
                        }
                        ctx->cur_live_after = live_after[j + 1u];
                        if (ok) {
                            uint16_t p2_u8 = ctx->val_u8, p2_u16 = ctx->val_u16, p2_nz = ctx->val_nz;
                            ok = encode_inst(ctx, mf, &f_nxt);
                            t1_apply_range_after(ctx, &f_nxt, p2_u8, p2_u16, p2_nz);
                        }
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (ins->op == MI_T2_LI && (uint32_t)ins->ops[1].u.imm <= 255u &&
                               (nxt->op == MI_T2_SHL || (nxt->op == MI_T2_LSR && nxt->aux_id == 0u) ||
                                nxt->op == MI_T2_ASR) &&
                               nxt->op_count == 3u &&
                               is_lo(nxt->ops[0].u.preg) &&
                               nxt->ops[1].u.preg == hi &&
                               nxt->ops[2].u.preg == nxt->ops[0].u.preg) {
                        MPReg dl = nxt->ops[0].u.preg;
                        uint32_t avoid = reg_bit(dl);
                        bool np2 = false;
                        MPReg pt = pick_scratch_lo_with_live(ctx, avoid, live_after[j + 1u], &np2);
                        T1AluOp sop = (nxt->op == MI_T2_SHL) ? T1_ALU_LSL
                                    : (nxt->op == MI_T2_LSR) ? T1_ALU_LSR : T1_ALU_ASR;
                        if (np2) emit_push_mask(ctx, reg_bit(pt));
                        else inv_cache_reg(ctx, pt);
                        emit16(ctx, t1_movs_imm(rnum(pt), (uint32_t)ins->ops[1].u.imm));
                        emit16(ctx, t1_alu2(sop, rnum(pt), rnum(dl)));
                        emit16(ctx, t1_mov_any(rnum(dl), rnum(pt)));
                        inv_cache_reg(ctx, dl);
                        if (np2) emit_pop_mask(ctx, reg_bit(pt));
                        inv_flags(ctx);
                        skip[j + 1u] = 1u;
                        continue;
                    } else if (ins->op == MI_T2_LD && ins->width == 4u) {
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
                                emit_push_mask(ctx, reg_bit(pt));
                                emit16(ctx, t1_ldr_sp(rnum(pt), (uint32_t)(ld + 4)));
                                ctx->cur_live_after = 0xFFFFu;
                                ok = encode_inst(ctx, mf, &f_nxt);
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
                                emit_push_mask(ctx, reg_bit(pt));
                                ctx->cur_live_after = 0xFFFFu;
                                ok = encode_inst(ctx, mf, &f_ins);
                                if (ok) ok = encode_inst(ctx, mf, &f_nxt);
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
                        emit_push_mask(ctx, reg_bit(pt));
                        ctx->cur_live_after = 0xFFFFu;
                        ok = encode_inst(ctx, mf, &f_ins);
                        if (ok && (live_after[last_k] & reg_bit(hi)) != 0u) {
                            emit16(ctx, t1_mov_any(rnum(hi), rnum(pt)));
                        }
                        for (uint32_t k = j + 1u; ok && k <= last_k; ++k) {
                            MInst f_cand = t1_replace_reg(&blk->insts.data[k], hi, pt, false, true);
                            ok = encode_inst(ctx, mf, &f_cand);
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
                        ok = encode_inst(ctx, mf, &f_mid);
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
                            ok = encode_inst(ctx, mf, &f_cons);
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
                        ok = encode_inst(ctx, mf, &f_nxt);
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
                        ok = encode_inst(ctx, mf, &f_ins);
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
                            ok = encode_inst(ctx, mf, &work[j]);
                            t1_apply_range_after(ctx, &work[j], pre_u8, pre_u16, pre_nz);
                            inv_cache_reg(ctx, hi);
                            maybe_flush_ltorg(ctx, false);
                            continue;
                        }
                    }
                }
            }

            ctx->cur_live_after = live_after[j];

            /* 7. Conditional branch optimizations */
            uint8_t br_tgt_idx = 0u;
            if (arm_is_cond_br(ins->op, &br_tgt_idx)) {
                uint32_t nxt_idx = j + 1u;
                while (nxt_idx < ninst && skip[nxt_idx]) nxt_idx++;

                if (t1_try_emit_phi_backedge(ctx, mf, blk, b, next_live, live_in,
                                             j, nxt_idx, skip)) {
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
                            MCond cc = MCOND_EQ;
                            emit_cond_cmp(ctx, ins, &cc);
                            emit_cond_branch_blk(ctx, pir_asm_invert_cond(cc), t_false);
                            if (t_true != next_live) {
                                emit_branch_blk(ctx, t_true);
                            }
                            skip[nxt_idx] = 1u;
                            maybe_flush_ltorg(ctx, t_true != next_live);
                            continue;
                        }
                    }
                }
            }

            uint16_t pre_u8 = ctx->val_u8, pre_u16 = ctx->val_u16, pre_nz = ctx->val_nz;
            ok = encode_inst(ctx, mf, ins);
            t1_apply_range_after(ctx, ins, pre_u8, pre_u16, pre_nz);
            maybe_flush_ltorg(ctx, false);
        }

        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
        if (work != work_buf) free(work);
    }

    if (ok) {
        flush_ltorg(ctx, true);
    }
    return ok && !ctx->encode_err;
}

static bool t1_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    T1EncCtx *ctx = (T1EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec    = pir_obj_begin_func_section(ctx->base.obj, fn, false, 4u);
    ctx->cur_fn_idx = mf->fn_index;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    bool *blk_skip_init = NULL;
    if (nb > 0u) {
        blk_skip_init = (bool *)malloc((size_t)nb * sizeof(bool));
        if (!blk_skip_init) abort();
        memcpy(blk_skip_init, blk_skip, (size_t)nb * sizeof(bool));
    }
    ctx->blk_redir = blk_redir;
    ctx->blk_skip  = blk_skip;

    uint64_t ret_live = arm_ret_live_mask(mf);
    uint64_t *live_in = arm_compute_live_in(mf, ret_live);
    uint16_t *u8_in = NULL, *u16_in = NULL, *nz_in = NULL;
    t1_compute_val_ranges(mf, &u8_in, &u16_in, &nz_in);
    ctx->saved_lo_mask = 0u;
    ctx->has_fixed_fp  = t1_check_fixed_fp(mf, &ctx->saved_lo_mask);

    uint32_t *blk_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *blk_size = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    uint8_t  *blk_relax_b8   = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    uint8_t  *blk_relax_b11  = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    if (!blk_off || !blk_size || !actual_blk_off || !blk_relax_b8 || !blk_relax_b11) abort();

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
        bsz += 8u;
        blk_size[b] = bsz;
        cur_off += bsz;
    }
    blk_off[nb] = cur_off;
    bool *blk_in_loop = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    if (!blk_in_loop) abort();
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
    ctx->blk_off        = blk_off;
    ctx->blk_size       = blk_size;
    ctx->blk_in_loop    = blk_in_loop;
    ctx->actual_blk_off = actual_blk_off;
    ctx->blk_relax_b8   = blk_relax_b8;
    ctx->blk_relax_b11  = blk_relax_b11;

    uint64_t fn_start = cur_pos(ctx);
    ctx->fn_start     = fn_start;
    uint32_t fn_sym   = pir_obj_define_sym(ctx->base.obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage),
                                           PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->base.obj->secs[ctx->cur_sec].reloc_len;

    bool ok = false;
    uint32_t rlvl = 0u;
    for (uint32_t attempt = 0u; attempt < 12u; ++attempt) {
        ctx->base.obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->base.obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len       = 0u;
        ctx->lit_ent_len   = 0u;
        ctx->lit_ref_len   = 0u;
        ctx->lit_first_pos = 0u;
        ctx->encode_err    = false;
        ctx->relax_level   = rlvl;
        inv_cache(ctx);
        if (nb > 0u) {
            memcpy(blk_skip, blk_skip_init, (size_t)nb * sizeof(bool));
            memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));
        }

        if (!t1_emit_function_pass(ctx, mf, live_in, ret_live, u8_in, u16_in, nz_in, actual_blk_off)) {
            ok = false;
            break;
        }

        /* Patch all 16-bit B8 / B11 branch fixups; selectively relax only overflowing source blocks
         * first, falling back to global relaxation levels 1 and 2 if needed. */
        bool b8_fail   = false;
        bool b11_fail  = false;
        bool b24_fail  = false;
        bool newly_rel = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const T1Fixup *fx = &ctx->fixups[fi];
            if (fx->kind == T1_FIX_B8) {
                if (!patch_b8(ctx, fx->pos, actual_blk_off[fx->target_b])) {
                    b8_fail = true;
                    if (fx->src_blk < nb && !blk_relax_b8[fx->src_blk]) {
                        blk_relax_b8[fx->src_blk] = 1u;
                        newly_rel = true;
                    }
                }
            } else if (fx->kind == T1_FIX_CBZ) {
                if (!patch_cbz(ctx, fx->pos, actual_blk_off[fx->target_b])) {
                    b8_fail = true;
                    if (fx->src_blk < nb && !blk_relax_b8[fx->src_blk]) {
                        blk_relax_b8[fx->src_blk] = 1u;
                        newly_rel = true;
                    }
                }
            } else if (fx->kind == T1_FIX_B11) {
                if (!patch_b11(ctx, fx->pos, actual_blk_off[fx->target_b])) {
                    b11_fail = true;
                    if (fx->src_blk < nb && !blk_relax_b11[fx->src_blk]) {
                        blk_relax_b11[fx->src_blk] = 1u;
                        newly_rel = true;
                    }
                }
            } else if (fx->kind == T1_FIX_B24) {
                if (!patch_b24(ctx, fx->pos, actual_blk_off[fx->target_b])) {
                    b24_fail = true;
                }
            }
        }
        if (b24_fail) {
            ok = false;
            break;
        }
        if (b8_fail || b11_fail) {
            if (rlvl == 0u && newly_rel && attempt < 8u) {
                continue;
            }
            if (b11_fail) {
                if (rlvl >= 2u) { ok = false; break; }
                rlvl = 2u;
            } else {
                if (rlvl >= 1u) { ok = false; break; }
                rlvl = 1u;
            }
            continue;
        }

        /* Emit R_ARM_ABS32 relocations for jump-table & far-branch literal words via local NOTYPE base */
        uint32_t fn_base_sym = UINT32_MAX;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const T1Fixup *fx = &ctx->fixups[fi];
            if (fx->kind != T1_FIX_WORD_BLK && fx->kind != T1_FIX_WORD_OFF) continue;
            if (fn_base_sym == UINT32_MAX) {
                char bname[64];
                snprintf(bname, sizeof(bname), ".LF%u_base", ctx->cur_fn_idx);
                fn_base_sym = pir_obj_define_sym(ctx->base.obj, bname, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            }
            if (fx->kind == T1_FIX_WORD_BLK) {
                int64_t add = (int64_t)(actual_blk_off[fx->target_b] - fn_start) + 1;
                pir_obj_add_reloc(ctx->base.obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS32, add);
            } else {
                pir_obj_add_reloc(ctx->base.obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS32, fx->addend);
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->base.obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir      = NULL;
    ctx->blk_skip       = NULL;
    ctx->blk_off        = NULL;
    ctx->blk_size       = NULL;
    ctx->blk_in_loop    = NULL;
    ctx->actual_blk_off = NULL;
    ctx->blk_relax_b8   = NULL;
    ctx->blk_relax_b11  = NULL;
    free(blk_redir);
    free(blk_skip);
    free(blk_skip_init);
    free(blk_off);
    free(blk_size);
    free(blk_in_loop);
    free(actual_blk_off);
    free(blk_relax_b8);
    free(blk_relax_b11);
    free(live_in);
    free(u8_in);
    free(u16_in);
    free(nz_in);
    return ok;
}

static bool t1_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    T1EncCtx *ctx = (T1EncCtx *)em->ctx;
    free(ctx->fixups);
    free(ctx->lit_ents);
    free(ctx->lit_refs);
    ctx->fixups      = NULL;
    ctx->fix_len     = 0u;
    ctx->fix_cap     = 0u;
    ctx->lit_ents    = NULL;
    ctx->lit_ent_len = 0u;
    ctx->lit_ent_cap = 0u;
    ctx->lit_refs    = NULL;
    ctx->lit_ref_len = 0u;
    ctx->lit_ref_cap = 0u;
    return true;
}

void pir_thumb1_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    T1EncCtx *ctx = (T1EncCtx *)calloc(1u, sizeof(T1EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, t1_obj_emit_function);
    em->emit_module_footer = t1_obj_emit_footer;
}

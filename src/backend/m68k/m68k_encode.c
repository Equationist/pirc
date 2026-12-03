/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 Direct ELF32 Big-Endian Machine-Code Encoder.
 *
 * Targets MC68040 (`m68k-unknown-elf`, `m68k-unknown-linux-gnu`) with full
 * hardware 32x32->32/64 muls.l/mulu.l, 32/32->32 divs.l/divu.l, cas.{b,w,l}
 * atomics, IEEE-754 single/double FPU (%fp0..%fp7), switch jump tables,
 * floating-point literal pools, and Linux Local-Exec TLS (`__m68k_read_tp` +
 * `R_68K_TLS_LE32`).
 *
 * All encodings are big-endian 16-bit instruction words matching the Motorola
 * M68000PRM / MC68040 specification and `tests/m68k_exec/m68k_as.c`.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard ELF32 Motorola 68k SHT_RELA relocation types (LLVM ELFRelocs/M68k.def) */
#define R_68K_32       1u
#define R_68K_PC32     4u
#define R_68K_TLS_LE32 37u

/* MC68040 FPU format encodings */
#define M68K_FPFMT_L 0u
#define M68K_FPFMT_S 1u
#define M68K_FPFMT_X 2u
#define M68K_FPFMT_D 5u

/* MC68040 FPU opmode encodings */
#define M68K_FPOP_FMOVE  0x00u
#define M68K_FPOP_FSMOVE 0x40u
#define M68K_FPOP_FDMOVE 0x44u
#define M68K_FPOP_FINTRZ 0x03u
#define M68K_FPOP_FSQRT  0x04u
#define M68K_FPOP_FSSQRT 0x41u
#define M68K_FPOP_FDSQRT 0x45u
#define M68K_FPOP_FABS   0x18u
#define M68K_FPOP_FNEG   0x1Au
#define M68K_FPOP_FDIV   0x20u
#define M68K_FPOP_FSDIV  0x60u
#define M68K_FPOP_FDDIV  0x64u
#define M68K_FPOP_FADD   0x22u
#define M68K_FPOP_FSADD  0x62u
#define M68K_FPOP_FDADD  0x66u
#define M68K_FPOP_FMUL   0x23u
#define M68K_FPOP_FSMUL  0x63u
#define M68K_FPOP_FDMUL  0x67u
#define M68K_FPOP_FSUB   0x28u
#define M68K_FPOP_FSSUB  0x68u
#define M68K_FPOP_FDSUB  0x6Cu
#define M68K_FPOP_FCMP   0x38u

/* MC68040 FPU branch predicate codes */
#define M68K_FBPRED_EQ   0x01u
#define M68K_FBPRED_OGT  0x02u
#define M68K_FBPRED_OGE  0x03u
#define M68K_FBPRED_OLT  0x04u
#define M68K_FBPRED_OLE  0x05u
#define M68K_FBPRED_OGL  0x06u
#define M68K_FBPRED_UN   0x08u
#define M68K_FBPRED_UEQ  0x09u
#define M68K_FBPRED_UGT  0x0Au
#define M68K_FBPRED_UGE  0x0Bu
#define M68K_FBPRED_ULT  0x0Cu
#define M68K_FBPRED_ULE  0x0Du
#define M68K_FBPRED_NE   0x0Eu

/* Integer condition codes (4-bit cc field for Bcc / Scc) */
#define M68K_CC_T   0x0u /* bra / st */
#define M68K_CC_F   0x1u /* sf */
#define M68K_CC_HI  0x2u
#define M68K_CC_LS  0x3u
#define M68K_CC_CC  0x4u
#define M68K_CC_CS  0x5u
#define M68K_CC_NE  0x6u
#define M68K_CC_EQ  0x7u
#define M68K_CC_VC  0x8u
#define M68K_CC_VS  0x9u
#define M68K_CC_PL  0xAu
#define M68K_CC_MI  0xBu
#define M68K_CC_GE  0xCu
#define M68K_CC_LT  0xDu
#define M68K_CC_GT  0xEu
#define M68K_CC_LE  0xFu

typedef enum {
    M68K_EA_DN = 0,
    M68K_EA_AN,
    M68K_EA_IND,
    M68K_EA_POSTINC,
    M68K_EA_PREDEC,
    M68K_EA_DISP16,
    M68K_EA_INDEX,
    M68K_EA_ABS32,
    M68K_EA_IMM,
} M68kEaKind;

typedef struct {
    M68kEaKind kind;
    uint8_t    reg;
    uint8_t    idx_reg;
    bool       idx_is_a;
    uint8_t    scale;        /* 0=1, 1=2, 2=4, 3=8 */
    uint32_t   val;
    bool       has_reloc;
    uint32_t   rel_sym;
    uint32_t   rel_elf_type; /* 0 => PIR_REL_ABS32 (R_68K_32), else raw ELF r_type */
    int64_t    rel_addend;
} M68kEa;

typedef struct {
    uint32_t sec_idx;
    uint64_t pos;       /* Offset of 32-bit PC-relative displacement field */
    uint32_t target_b;  /* Redirected target MIR block ID */
} M68kBranchFixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    PirConstPool         pool;
    uint32_t            *cpool_syms;
    uint32_t             cpool_syms_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
    M68kBranchFixup     *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    MPReg                cc_reg;
    bool                 cc_v_zero;
} M68kEncCtx;

/* =========================================================================
 * Register & Condition Code Helpers
 * ========================================================================= */

static bool m68k_is_a_reg(MPReg r) {
    return r >= 8u && r < 16u;
}

static bool m68k_is_fp_preg(MPReg r) {
    return r >= 32u && r < 40u;
}

static uint8_t m68k_dnum(MPReg r) {
    return (uint8_t)(r & 7u);
}

static uint8_t m68k_anum(MPReg r) {
    return (uint8_t)((r - 8u) & 7u);
}

static uint8_t m68k_fpnum(MPReg r) {
    return (uint8_t)((r - 32u) & 7u);
}

static uint8_t m68k_cond_code(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return M68K_CC_EQ;
        case MCOND_NE: return M68K_CC_NE;
        case MCOND_LT: return M68K_CC_LT;
        case MCOND_LE: return M68K_CC_LE;
        case MCOND_GT: return M68K_CC_GT;
        case MCOND_GE: return M68K_CC_GE;
        case MCOND_CC: return M68K_CC_CS; /* unsigned < (borrow set on m68k) */
        case MCOND_LS: return M68K_CC_LS;
        case MCOND_HI: return M68K_CC_HI;
        case MCOND_CS: return M68K_CC_CC; /* unsigned >= (borrow clear on m68k) */
        case MCOND_MI: return M68K_CC_MI;
        case MCOND_PL: return M68K_CC_PL;
        case MCOND_VS: return M68K_CC_VS;
        case MCOND_VC: return M68K_CC_VC;
        case MCOND_P:  return M68K_CC_T;
        case MCOND_NP: return M68K_CC_F;
    }
    return M68K_CC_EQ;
}

static MCond m68k_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LE: return MCOND_GT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_HI: return MCOND_LS;
        case MCOND_LS: return MCOND_HI;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
}

static uint8_t m68k_fbr_pred(uint32_t pir_pred) {
    static const uint8_t PREDS[12] = {
        M68K_FBPRED_EQ,  /* 0: OEQ */
        M68K_FBPRED_OGL, /* 1: ONE */
        M68K_FBPRED_OLT, /* 2: OLT */
        M68K_FBPRED_OLE, /* 3: OLE */
        M68K_FBPRED_OGT, /* 4: OGT */
        M68K_FBPRED_OGE, /* 5: OGE */
        M68K_FBPRED_UEQ, /* 6: UEQ */
        M68K_FBPRED_NE,  /* 7: UNE */
        M68K_FBPRED_ULT, /* 8: ULT */
        M68K_FBPRED_ULE, /* 9: ULE */
        M68K_FBPRED_UGT, /* 10: UGT */
        M68K_FBPRED_UGE  /* 11: UGE */
    };
    return (pir_pred < 12u) ? PREDS[pir_pred] : M68K_FBPRED_EQ;
}

static inline uint32_t m68k_redir(const M68kEncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static inline uint64_t cur_pos(const M68kEncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static inline void emit16(M68kEncCtx *ctx, uint16_t w) {
    pir_obj_emit_u16_be(ctx->obj, ctx->cur_sec, w);
}

static inline void emit32(M68kEncCtx *ctx, uint32_t v) {
    pir_obj_emit_u32_be(ctx->obj, ctx->cur_sec, v);
}

static void add_branch_fixup(M68kEncCtx *ctx, uint64_t pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        M68kBranchFixup *nf = (M68kBranchFixup *)realloc(ctx->fixups, (size_t)nc * sizeof(M68kBranchFixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    M68kBranchFixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->sec_idx  = ctx->cur_sec;
    fx->pos      = pos;
    fx->target_b = target_b;
}

static uint16_t rev16(uint16_t m) {
    uint16_t out = 0u;
    for (uint32_t b = 0u; b < 16u; ++b) {
        if ((m & (1u << b)) != 0u) out |= (uint16_t)(1u << (15u - b));
    }
    return out;
}

static uint8_t rev8(uint8_t m) {
    uint8_t out = 0u;
    for (uint32_t b = 0u; b < 8u; ++b) {
        if ((m & (1u << b)) != 0u) out |= (uint8_t)(1u << (7u - b));
    }
    return out;
}

static MPReg pick_tmp_d(MPReg avoid1, MPReg avoid2, MPReg avoid3) {
    for (uint32_t r = 0u; r < 8u; ++r) {
        MPReg cand = M68K_D(r);
        if (cand != avoid1 && cand != avoid2 && cand != avoid3) return cand;
    }
    return M68K_D0;
}

/* =========================================================================
 * Effective Address Constructors & Emission
 * ========================================================================= */

static M68kEa ea_dn(uint8_t d) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_DN;
    e.reg  = (uint8_t)(d & 7u);
    return e;
}

static M68kEa ea_an(uint8_t a) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_AN;
    e.reg  = (uint8_t)(a & 7u);
    return e;
}

static M68kEa ea_preg(MPReg r) {
    return m68k_is_a_reg(r) ? ea_an(m68k_anum(r)) : ea_dn(m68k_dnum(r));
}

static M68kEa ea_ind(uint8_t a) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_IND;
    e.reg  = (uint8_t)(a & 7u);
    return e;
}

static M68kEa ea_postinc(uint8_t a) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_POSTINC;
    e.reg  = (uint8_t)(a & 7u);
    return e;
}

static M68kEa ea_predec(uint8_t a) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_PREDEC;
    e.reg  = (uint8_t)(a & 7u);
    return e;
}

static M68kEa ea_disp16(uint8_t a, int16_t disp) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_DISP16;
    e.reg  = (uint8_t)(a & 7u);
    e.val  = (uint32_t)(uint16_t)disp;
    return e;
}

static M68kEa ea_index(uint8_t a, MPReg idx, uint8_t scale) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind     = M68K_EA_INDEX;
    e.reg      = (uint8_t)(a & 7u);
    e.idx_is_a = m68k_is_a_reg(idx);
    e.idx_reg  = e.idx_is_a ? m68k_anum(idx) : m68k_dnum(idx);
    e.scale    = (uint8_t)(scale & 3u);
    e.val      = 0u;
    return e;
}

static M68kEa ea_imm(uint32_t v) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind = M68K_EA_IMM;
    e.val  = v;
    return e;
}

static M68kEa ea_imm_reloc(uint32_t sym_idx, uint32_t elf_rtype, int64_t addend) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind         = M68K_EA_IMM;
    e.val          = 0u;
    e.has_reloc    = true;
    e.rel_sym      = sym_idx;
    e.rel_elf_type = elf_rtype;
    e.rel_addend   = addend;
    return e;
}

static M68kEa ea_abs32_reloc(uint32_t sym_idx, int64_t addend) {
    M68kEa e;
    memset(&e, 0, sizeof(e));
    e.kind         = M68K_EA_ABS32;
    e.val          = 0u;
    e.has_reloc    = true;
    e.rel_sym      = sym_idx;
    e.rel_elf_type = 0u; /* PIR_REL_ABS32 -> R_68K_32 */
    e.rel_addend   = addend;
    return e;
}

static uint16_t ea_bits(const M68kEa *ea) {
    switch (ea->kind) {
        case M68K_EA_DN:      return (uint16_t)(0x00u | ea->reg);
        case M68K_EA_AN:      return (uint16_t)(0x08u | ea->reg);
        case M68K_EA_IND:     return (uint16_t)(0x10u | ea->reg);
        case M68K_EA_POSTINC: return (uint16_t)(0x18u | ea->reg);
        case M68K_EA_PREDEC:  return (uint16_t)(0x20u | ea->reg);
        case M68K_EA_DISP16:  return (uint16_t)(0x28u | ea->reg);
        case M68K_EA_INDEX:   return (uint16_t)(0x30u | ea->reg);
        case M68K_EA_ABS32:   return 0x39u;
        case M68K_EA_IMM:     return 0x3Cu;
    }
    return 0u;
}

static void emit_ea_ext(M68kEncCtx *ctx, const M68kEa *ea, uint8_t size_bytes) {
    switch (ea->kind) {
        case M68K_EA_DISP16:
            emit16(ctx, (uint16_t)(ea->val & 0xFFFFu));
            break;
        case M68K_EA_INDEX: {
            /* Brief format extension word: D/A, Xn, W/L=1 (.l), scale, 0, d8 */
            uint16_t ext = (uint16_t)((ea->idx_is_a ? (1u << 15u) : 0u) |
                                      ((uint32_t)ea->idx_reg << 12u) |
                                      (1u << 11u) |
                                      ((uint32_t)ea->scale << 9u) |
                                      (ea->val & 0xFFu));
            emit16(ctx, ext);
            break;
        }
        case M68K_EA_ABS32: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, ea->val);
            if (ea->has_reloc) {
                if (ea->rel_elf_type != 0u) {
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos,
                                          ea->rel_sym, ea->rel_elf_type, ea->rel_addend);
                } else {
                    pir_obj_add_reloc(ctx->obj, ctx->cur_sec, pos,
                                      ea->rel_sym, PIR_REL_ABS32, ea->rel_addend);
                }
            }
            break;
        }
        case M68K_EA_IMM:
            if (size_bytes == 1u) {
                emit16(ctx, (uint16_t)(ea->val & 0xFFu));
            } else if (size_bytes == 2u) {
                emit16(ctx, (uint16_t)(ea->val & 0xFFFFu));
            } else {
                uint64_t pos = cur_pos(ctx);
                emit32(ctx, ea->val);
                if (ea->has_reloc) {
                    if (ea->rel_elf_type != 0u) {
                        pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos,
                                              ea->rel_sym, ea->rel_elf_type, ea->rel_addend);
                    } else {
                        pir_obj_add_reloc(ctx->obj, ctx->cur_sec, pos,
                                          ea->rel_sym, PIR_REL_ABS32, ea->rel_addend);
                    }
                }
            }
            break;
        case M68K_EA_DN:
        case M68K_EA_AN:
        case M68K_EA_IND:
        case M68K_EA_POSTINC:
        case M68K_EA_PREDEC:
            break;
    }
}

/* =========================================================================
 * Low-Level MC68040 Instruction Encoders
 * ========================================================================= */

static void enc_nop(M68kEncCtx *ctx)     { emit16(ctx, 0x4E71u); }
static void enc_rts(M68kEncCtx *ctx)     { emit16(ctx, 0x4E75u); }
static void enc_illegal(M68kEncCtx *ctx) { emit16(ctx, 0x4AFCu); }

static void enc_link_w(M68kEncCtx *ctx, uint8_t a, int16_t disp) {
    emit16(ctx, (uint16_t)(0x4E50u | (a & 7u)));
    emit16(ctx, (uint16_t)disp);
}

static void enc_unlk(M68kEncCtx *ctx, uint8_t a) {
    emit16(ctx, (uint16_t)(0x4E58u | (a & 7u)));
}

static void enc_moveq(M68kEncCtx *ctx, int8_t imm8, uint8_t dst_d) {
    emit16(ctx, (uint16_t)(0x7000u | ((uint32_t)(dst_d & 7u) << 9u) | (uint32_t)(uint8_t)imm8));
}

static void enc_move(M68kEncCtx *ctx, uint8_t sz, const M68kEa *src, const M68kEa *dst) {
    uint32_t szbits = (sz == 1u) ? 0x1000u : (sz == 2u) ? 0x3000u : 0x2000u;
    uint32_t se     = ea_bits(src);
    uint32_t de     = ea_bits(dst);
    uint32_t dmode  = (de >> 3u) & 7u;
    uint32_t dreg   = de & 7u;
    emit16(ctx, (uint16_t)(szbits | (dreg << 9u) | (dmode << 6u) | se));
    emit_ea_ext(ctx, src, sz);
    emit_ea_ext(ctx, dst, sz);
}

static void enc_movea_l(M68kEncCtx *ctx, const M68kEa *src, uint8_t dst_a) {
    emit16(ctx, (uint16_t)(0x2040u | ((uint32_t)(dst_a & 7u) << 9u) | ea_bits(src)));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_lea(M68kEncCtx *ctx, const M68kEa *src, uint8_t dst_a) {
    emit16(ctx, (uint16_t)(0x41C0u | ((uint32_t)(dst_a & 7u) << 9u) | ea_bits(src)));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_movem_push_sp(M68kEncCtx *ctx, uint16_t mask) {
    /* movem.l list, -(%sp) : 0x48C0 | 0x27 = 0x48E7, reversed 16-bit regmask */
    emit16(ctx, 0x48E7u);
    emit16(ctx, rev16(mask));
}

static void enc_movem_pop_sp(M68kEncCtx *ctx, uint16_t mask) {
    /* movem.l (%sp)+, list : 0x4CC0 | 0x1F = 0x4CDF, direct 16-bit regmask */
    emit16(ctx, 0x4CDFu);
    emit16(ctx, mask);
}

static void enc_fmovem_push_sp(M68kEncCtx *ctx, uint8_t mask) {
    /* fmovem.x list, -(%sp) : 0xF227, 0xE000 | mask (FP0=bit 0 .. FP7=bit 7) */
    emit16(ctx, 0xF227u);
    emit16(ctx, (uint16_t)(0xE000u | mask));
}

static void enc_fmovem_pop_sp(M68kEncCtx *ctx, uint8_t mask) {
    /* fmovem.x (%sp)+, list : 0xF21F, 0xD000 | rev8(mask) (FP0=bit 7 .. FP7=bit 0) */
    emit16(ctx, 0xF21Fu);
    emit16(ctx, (uint16_t)(0xD000u | rev8(mask)));
}

static void enc_adda_l(M68kEncCtx *ctx, const M68kEa *src, uint8_t dst_a) {
    emit16(ctx, (uint16_t)(0xD1C0u | ((uint32_t)(dst_a & 7u) << 9u) | ea_bits(src)));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_alu_l_ea_dn(M68kEncCtx *ctx, uint16_t base, const M68kEa *src, uint8_t dst_d) {
    emit16(ctx, (uint16_t)((uint32_t)base | ((uint32_t)(dst_d & 7u) << 9u) | ea_bits(src)));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_alu_l_imm_dn(M68kEncCtx *ctx, uint16_t base, uint32_t imm, uint8_t dst_d) {
    emit16(ctx, (uint16_t)((uint32_t)base | (dst_d & 7u)));
    emit32(ctx, imm);
}

static void enc_eor_l_dd(M68kEncCtx *ctx, uint8_t src_d, uint8_t dst_d) {
    emit16(ctx, (uint16_t)(0xB180u | ((uint32_t)(src_d & 7u) << 9u) | (dst_d & 7u)));
}

static void enc_tst_l(M68kEncCtx *ctx, const M68kEa *ea) {
    emit16(ctx, (uint16_t)(0x4A80u | ea_bits(ea)));
    emit_ea_ext(ctx, ea, 4u);
}

static void enc_ext_l(M68kEncCtx *ctx, uint8_t d)  { emit16(ctx, (uint16_t)(0x48C0u | (d & 7u))); }
static void enc_extb_l(M68kEncCtx *ctx, uint8_t d) { emit16(ctx, (uint16_t)(0x49C0u | (d & 7u))); }

static void enc_mul_l(M68kEncCtx *ctx, bool is_signed, const M68kEa *src, uint8_t dst_d) {
    uint32_t sbit = is_signed ? (1u << 11u) : 0u;
    emit16(ctx, (uint16_t)(0x4C00u | ea_bits(src)));
    emit16(ctx, (uint16_t)(((uint32_t)(dst_d & 7u) << 12u) | sbit));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_mul_wide_l(M68kEncCtx *ctx, bool is_signed, const M68kEa *src, uint8_t dhi, uint8_t dlo) {
    uint32_t sbit = is_signed ? (1u << 11u) : 0u;
    emit16(ctx, (uint16_t)(0x4C00u | ea_bits(src)));
    emit16(ctx, (uint16_t)(((uint32_t)(dlo & 7u) << 12u) | sbit | (1u << 10u) | (dhi & 7u)));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_div_l(M68kEncCtx *ctx, bool is_signed, const M68kEa *src, uint8_t dst_d) {
    uint32_t sbit = is_signed ? (1u << 11u) : 0u;
    uint32_t dq   = (uint32_t)(dst_d & 7u);
    emit16(ctx, (uint16_t)(0x4C40u | ea_bits(src)));
    emit16(ctx, (uint16_t)((dq << 12u) | sbit | dq));
    emit_ea_ext(ctx, src, 4u);
}

static void enc_shift_l_imm(M68kEncCtx *ctx, bool is_left, bool is_logical, uint32_t step, uint8_t dst_d) {
    uint32_t dr = is_left ? (1u << 8u) : 0u;
    uint32_t tp = is_logical ? (1u << 3u) : 0u;
    uint32_t c3 = step & 7u;
    emit16(ctx, (uint16_t)(0xE080u | (c3 << 9u) | dr | tp | (dst_d & 7u)));
}

static void enc_shift_l_reg(M68kEncCtx *ctx, bool is_left, bool is_logical, uint8_t cnt_d, uint8_t dst_d) {
    uint32_t dr = is_left ? (1u << 8u) : 0u;
    uint32_t tp = is_logical ? (1u << 3u) : 0u;
    emit16(ctx, (uint16_t)(0xE0A0u | ((uint32_t)(cnt_d & 7u) << 9u) | dr | tp | (dst_d & 7u)));
}

static void enc_scc(M68kEncCtx *ctx, uint8_t cc, uint8_t dst_d) {
    emit16(ctx, (uint16_t)(0x50C0u | ((uint32_t)(cc & 0xFu) << 8u) | (dst_d & 7u)));
}

static uint64_t enc_bcc_local(M68kEncCtx *ctx, uint8_t cc) {
    emit16(ctx, (uint16_t)(0x60FFu | ((uint32_t)(cc & 0xFu) << 8u)));
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, 0u);
    return pos;
}

static void enc_bcc_block(M68kEncCtx *ctx, uint8_t cc, uint32_t target_blk) {
    uint64_t pos = enc_bcc_local(ctx, cc);
    add_branch_fixup(ctx, pos, target_blk);
}

static uint64_t enc_fbcc_local(M68kEncCtx *ctx, uint8_t pred) {
    emit16(ctx, (uint16_t)(0xF2C0u | (pred & 0x3Fu)));
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, 0u);
    return pos;
}

static void enc_fbcc_block(M68kEncCtx *ctx, uint8_t pred, uint32_t target_blk) {
    uint64_t pos = enc_fbcc_local(ctx, pred);
    add_branch_fixup(ctx, pos, target_blk);
}

static void patch_local_branch(M68kEncCtx *ctx, uint64_t disp_pos, uint64_t target_pos) {
    int32_t disp = (int32_t)((int64_t)target_pos - (int64_t)disp_pos);
    pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, disp_pos, (uint32_t)disp);
}

static void enc_jsr(M68kEncCtx *ctx, const M68kEa *ea) {
    emit16(ctx, (uint16_t)(0x4E80u | ea_bits(ea)));
    emit_ea_ext(ctx, ea, 4u);
}

static void enc_jmp(M68kEncCtx *ctx, const M68kEa *ea) {
    emit16(ctx, (uint16_t)(0x4EC0u | ea_bits(ea)));
    emit_ea_ext(ctx, ea, 4u);
}

static void enc_cas(M68kEncCtx *ctx, uint8_t sz, uint8_t dc, uint8_t du, const M68kEa *mem) {
    uint32_t szb = (sz == 1u) ? 1u : (sz == 2u) ? 2u : 3u;
    emit16(ctx, (uint16_t)(0x08C0u | (szb << 9u) | ea_bits(mem)));
    emit16(ctx, (uint16_t)(((uint32_t)(du & 7u) << 6u) | (dc & 7u)));
    emit_ea_ext(ctx, mem, 4u);
}

static void enc_fpu_rr(M68kEncCtx *ctx, uint8_t opm, uint8_t src_fp, uint8_t dst_fp) {
    emit16(ctx, 0xF200u);
    emit16(ctx, (uint16_t)(((uint32_t)(src_fp & 7u) << 10u) |
                           ((uint32_t)(dst_fp & 7u) << 7u) |
                           (uint32_t)opm));
}

static void enc_fpu_ea_to_fp(M68kEncCtx *ctx, uint8_t opm, uint8_t fmt, uint8_t fmt_bytes,
                             const M68kEa *src, uint8_t dst_fp) {
    emit16(ctx, (uint16_t)(0xF200u | ea_bits(src)));
    emit16(ctx, (uint16_t)(0x4000u | ((uint32_t)(fmt & 7u) << 10u) |
                           ((uint32_t)(dst_fp & 7u) << 7u) |
                           (uint32_t)opm));
    emit_ea_ext(ctx, src, fmt_bytes);
}

static void enc_fpu_fp_to_ea(M68kEncCtx *ctx, uint8_t fmt, uint8_t fmt_bytes,
                             uint8_t src_fp, const M68kEa *dst) {
    emit16(ctx, (uint16_t)(0xF200u | ea_bits(dst)));
    emit16(ctx, (uint16_t)(0x6000u | ((uint32_t)(fmt & 7u) << 10u) |
                           ((uint32_t)(src_fp & 7u) << 7u)));
    emit_ea_ext(ctx, dst, fmt_bytes);
}

/* =========================================================================
 * Constant Pool (.rodata) & Compound Lowering Helpers
 * ========================================================================= */

static uint32_t m68k_cpool_sym(M68kEncCtx *ctx, uint8_t width, uint64_t bits) {
    uint32_t old_len = ctx->pool.len;
    uint32_t cid     = pir_const_pool_add(&ctx->pool, bits, width);
    if (cid < old_len) return ctx->cpool_syms[cid];

    if (cid >= ctx->cpool_syms_cap) {
        uint32_t nc = ctx->cpool_syms_cap ? ctx->cpool_syms_cap * 2u : 16u;
        while (nc <= cid) nc *= 2u;
        uint32_t *ns = (uint32_t *)realloc(ctx->cpool_syms, (size_t)nc * sizeof(uint32_t));
        if (!ns) abort();
        ctx->cpool_syms     = ns;
        ctx->cpool_syms_cap = nc;
    }

    uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
    pir_obj_sec_align(ctx->obj, ro_sec, 4u);
    uint64_t off = ctx->obj->secs[ro_sec].len;
    if (width == 4u) {
        pir_obj_emit_u32_be(ctx->obj, ro_sec, (uint32_t)(bits & 0xFFFFFFFFu));
    } else {
        pir_obj_emit_u64_be(ctx->obj, ro_sec, bits);
    }

    char cname[64];
    snprintf(cname, sizeof(cname), ".Lfc_%u_%u", ctx->cur_fn_idx, cid);
    uint32_t sym = pir_obj_define_sym(ctx->obj, cname, true, ro_sec, off,
                                      (uint64_t)width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    ctx->cpool_syms[cid] = sym;
    return sym;
}

static void enc_lea_cpool_a0(M68kEncCtx *ctx, uint8_t width, uint64_t bits) {
    uint32_t sym = m68k_cpool_sym(ctx, width, bits);
    M68kEa ea = ea_abs32_reloc(sym, 0);
    enc_lea(ctx, &ea, 0u);
}

static M68kEa emit_mem_ea(M68kEncCtx *ctx, MPReg base, int64_t disp) {
    if (m68k_is_a_reg(base)) {
        uint8_t a = m68k_anum(base);
        if (disp == 0) {
            return ea_ind(a);
        }
        if (disp >= -32768 && disp <= 32767) {
            return ea_disp16(a, (int16_t)disp);
        }
        M68kEa src_a = ea_an(a);
        M68kEa imm_d = ea_imm((uint32_t)(int32_t)disp);
        enc_movea_l(ctx, &src_a, 0u);
        enc_adda_l(ctx, &imm_d, 0u);
        return ea_ind(0u);
    }
    M68kEa src_d = ea_dn(m68k_dnum(base));
    enc_movea_l(ctx, &src_d, 0u);
    if (disp == 0) {
        return ea_ind(0u);
    }
    if (disp >= -32768 && disp <= 32767) {
        return ea_disp16(0u, (int16_t)disp);
    }
    M68kEa imm_d = ea_imm((uint32_t)(int32_t)disp);
    enc_adda_l(ctx, &imm_d, 0u);
    return ea_ind(0u);
}

typedef enum {
    M68K_BIN_ADD = 0,
    M68K_BIN_SUB,
    M68K_BIN_AND,
    M68K_BIN_OR,
    M68K_BIN_EOR,
    M68K_BIN_MULS,
} M68kGpBinKind;

static void enc_gp_bin_step(M68kEncCtx *ctx, M68kGpBinKind kind, const M68kEa *src, uint8_t dst_d) {
    switch (kind) {
        case M68K_BIN_ADD:  enc_alu_l_ea_dn(ctx, 0xD080u, src, dst_d); break;
        case M68K_BIN_SUB:  enc_alu_l_ea_dn(ctx, 0x9080u, src, dst_d); break;
        case M68K_BIN_AND:  enc_alu_l_ea_dn(ctx, 0xC080u, src, dst_d); break;
        case M68K_BIN_OR:   enc_alu_l_ea_dn(ctx, 0x8080u, src, dst_d); break;
        case M68K_BIN_EOR:  enc_eor_l_dd(ctx, src->reg, dst_d);        break;
        case M68K_BIN_MULS: enc_mul_l(ctx, true, src, dst_d);          break;
    }
}

static void emit_gp_binop(M68kEncCtx *ctx, M68kGpBinKind kind, MPReg dst, MPReg lhs, MPReg rhs,
                          bool allows_a0_src, bool is_comm) {
    uint8_t d = m68k_dnum(dst);
    M68kEa  e_dst = ea_dn(d);
    M68kEa  e_lhs = ea_preg(lhs);
    M68kEa  e_rhs = ea_preg(rhs);

    if (dst == lhs) {
        enc_gp_bin_step(ctx, kind, &e_rhs, d);
    } else if (is_comm && dst == rhs) {
        enc_gp_bin_step(ctx, kind, &e_lhs, d);
    } else if (dst != rhs) {
        enc_move(ctx, 4u, &e_lhs, &e_dst);
        enc_gp_bin_step(ctx, kind, &e_rhs, d);
    } else if (allows_a0_src) {
        M68kEa e_a0 = ea_an(0u);
        enc_movea_l(ctx, &e_rhs, 0u);
        enc_move(ctx, 4u, &e_lhs, &e_dst);
        enc_gp_bin_step(ctx, kind, &e_a0, d);
    } else {
        M68kEa push_sp = ea_predec(7u);
        M68kEa pop_sp  = ea_postinc(7u);
        enc_move(ctx, 4u, &e_rhs, &push_sp);
        enc_move(ctx, 4u, &e_lhs, &e_dst);
        if (kind == M68K_BIN_EOR) {
            MPReg tmp = pick_tmp_d(dst, lhs, MREG_NONE);
            uint8_t td = m68k_dnum(tmp);
            M68kEa e_tmp = ea_dn(td);
            M68kEa e_a0  = ea_an(0u);
            enc_movea_l(ctx, &e_tmp, 0u);
            enc_move(ctx, 4u, &pop_sp, &e_tmp);
            enc_eor_l_dd(ctx, td, d);
            enc_move(ctx, 4u, &e_a0, &e_tmp);
        } else {
            enc_gp_bin_step(ctx, kind, &pop_sp, d);
        }
    }
}

static void emit_fp_binop(M68kEncCtx *ctx, uint8_t opm, MPReg dst, MPReg lhs, MPReg rhs, bool is_comm) {
    uint8_t df = m68k_fpnum(dst);
    uint8_t lf = m68k_fpnum(lhs);
    uint8_t rf = m68k_fpnum(rhs);

    if (dst == lhs) {
        enc_fpu_rr(ctx, opm, rf, df);
    } else if (is_comm && dst == rhs) {
        enc_fpu_rr(ctx, opm, lf, df);
    } else if (dst != rhs) {
        enc_fpu_rr(ctx, M68K_FPOP_FMOVE, lf, df);
        enc_fpu_rr(ctx, opm, rf, df);
    } else {
        M68kEa push_sp = ea_predec(7u);
        M68kEa pop_sp  = ea_postinc(7u);
        enc_fpu_fp_to_ea(ctx, M68K_FPFMT_X, 12u, rf, &push_sp);
        enc_fpu_rr(ctx, M68K_FPOP_FMOVE, lf, df);
        enc_fpu_ea_to_fp(ctx, opm, M68K_FPFMT_X, 12u, &pop_sp, df);
    }
}

static void emit_shift_imm(M68kEncCtx *ctx, bool is_left, bool is_logical,
                           MPReg dst, MPReg src, uint32_t sh) {
    uint8_t d = m68k_dnum(dst);
    if (dst != src) {
        M68kEa e_src = ea_preg(src);
        M68kEa e_dst = ea_dn(d);
        enc_move(ctx, 4u, &e_src, &e_dst);
    }
    while (sh > 0u) {
        uint32_t step = (sh > 8u) ? 8u : sh;
        enc_shift_l_imm(ctx, is_left, is_logical, step, d);
        sh -= step;
    }
}

static void emit_shift_reg(M68kEncCtx *ctx, bool is_left, bool is_logical,
                           MPReg dst, MPReg lhs, MPReg cnt) {
    uint8_t d = m68k_dnum(dst);
    if (dst == lhs) {
        enc_shift_l_reg(ctx, is_left, is_logical, m68k_dnum(cnt), d);
    } else if (dst != cnt) {
        M68kEa e_lhs = ea_preg(lhs);
        M68kEa e_dst = ea_dn(d);
        enc_move(ctx, 4u, &e_lhs, &e_dst);
        enc_shift_l_reg(ctx, is_left, is_logical, m68k_dnum(cnt), d);
    } else {
        MPReg tmp  = pick_tmp_d(dst, lhs, MREG_NONE);
        uint8_t td = m68k_dnum(tmp);
        M68kEa e_tmp = ea_dn(td);
        M68kEa e_cnt = ea_dn(m68k_dnum(cnt));
        M68kEa e_lhs = ea_preg(lhs);
        M68kEa e_dst = ea_dn(d);
        M68kEa e_a0  = ea_an(0u);
        enc_movea_l(ctx, &e_tmp, 0u);
        enc_move(ctx, 4u, &e_cnt, &e_tmp);
        enc_move(ctx, 4u, &e_lhs, &e_dst);
        enc_shift_l_reg(ctx, is_left, is_logical, td, d);
        enc_move(ctx, 4u, &e_a0, &e_tmp);
    }
}

/* =========================================================================
 * MIR Instruction Encoder (100% parity with m68k_asm.c + Linux TLS)
 * ========================================================================= */

static bool encode_inst_m68k(M68kEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    (void)mf;
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI: {
            MPReg d   = ins->ops[0].u.preg;
            int64_t v = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            if (m68k_is_a_reg(d)) {
                M68kEa imm = ea_imm((uint32_t)(int32_t)v);
                enc_movea_l(ctx, &imm, m68k_anum(d));
            } else if (v >= -128 && v <= 127) {
                enc_moveq(ctx, (int8_t)v, m68k_dnum(d));
            } else {
                M68kEa imm = ea_imm((uint32_t)(int32_t)v);
                M68kEa dst = ea_dn(m68k_dnum(d));
                enc_move(ctx, 4u, &imm, &dst);
            }
            return true;
        }

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                M68kEa src = ea_preg(s);
                if (m68k_is_a_reg(d)) {
                    enc_movea_l(ctx, &src, m68k_anum(d));
                } else {
                    M68kEa dst = ea_dn(m68k_dnum(d));
                    enc_move(ctx, 4u, &src, &dst);
                }
            }
            return true;
        }

        case MI_T2_SYM_ADDR: {
            MPReg d          = ins->ops[0].u.preg;
            const char *name = ins->ops[1].u.sym.name;
            int64_t off      = ins->ops[1].u.sym.offset;
            bool is_tls      = ins->ops[1].u.sym.is_tls;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, name, false);

            if (is_tls && ctx->target->os != PIR_OS_BAREMETAL) {
                /* Linux / BSD ELF Local-Exec TLS:
                 *   movem.l %d0/%d1/%a1, -(%sp)
                 *   jsr __m68k_read_tp         (returns TP in %a0)
                 *   adda.l #(sym@TPOFF+off), %a0  (R_68K_TLS_LE32)
                 *   movem.l (%sp)+, %d0/%d1/%a1
                 *   move(a).l %a0, d
                 */
                uint32_t tp_sym = pir_obj_find_or_add_sym(ctx->obj, "__m68k_read_tp", false);
                uint16_t save_m = (uint16_t)((1u << 0u) | (1u << 1u) | (1u << 9u));
                M68kEa   tp_ea  = ea_abs32_reloc(tp_sym, 0);
                M68kEa   tpoff  = ea_imm_reloc(sym_idx, R_68K_TLS_LE32, off);
                M68kEa   e_a0   = ea_an(0u);
                enc_movem_push_sp(ctx, save_m);
                enc_jsr(ctx, &tp_ea);
                enc_adda_l(ctx, &tpoff, 0u);
                enc_movem_pop_sp(ctx, save_m);
                if (m68k_is_a_reg(d)) {
                    enc_movea_l(ctx, &e_a0, m68k_anum(d));
                } else {
                    M68kEa dst = ea_dn(m68k_dnum(d));
                    enc_move(ctx, 4u, &e_a0, &dst);
                }
            } else {
                M68kEa imm = ea_imm_reloc(sym_idx, 0u, off);
                if (m68k_is_a_reg(d)) {
                    enc_movea_l(ctx, &imm, m68k_anum(d));
                } else {
                    M68kEa dst = ea_dn(m68k_dnum(d));
                    enc_move(ctx, 4u, &imm, &dst);
                }
            }
            return true;
        }

        case MI_T2_LD: {
            MPReg d      = ins->ops[0].u.preg;
            MPReg base   = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool post_inc = ((ins->aux_id & 1u) != 0u && m68k_is_a_reg(base) && disp == 0);
            bool no_ext   = ((ins->aux_id & 2u) != 0u);
            M68kEa ea = post_inc ? ea_postinc(m68k_anum(base)) : emit_mem_ea(ctx, base, disp);

            if (m68k_is_a_reg(d)) {
                enc_movea_l(ctx, &ea, m68k_anum(d));
            } else {
                uint8_t dn = m68k_dnum(d);
                M68kEa dst = ea_dn(dn);
                if (ins->width == 1u) {
                    if (!ins->is_signed && !no_ext) enc_moveq(ctx, 0, dn);
                    enc_move(ctx, 1u, &ea, &dst);
                    if (ins->is_signed && !no_ext) enc_extb_l(ctx, dn);
                } else if (ins->width == 2u) {
                    if (!ins->is_signed && !no_ext) enc_moveq(ctx, 0, dn);
                    enc_move(ctx, 2u, &ea, &dst);
                    if (ins->is_signed && !no_ext) enc_ext_l(ctx, dn);
                } else {
                    enc_move(ctx, 4u, &ea, &dst);
                }
            }
            return true;
        }

        case MI_T2_ST: {
            MPReg base    = ins->ops[1].u.preg;
            int64_t disp  = ins->ops[2].u.imm;
            bool post_inc = ((ins->aux_id & 1u) != 0u && m68k_is_a_reg(base) && disp == 0);
            uint8_t sz    = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
            M68kEa ea = post_inc ? ea_postinc(m68k_anum(base)) : emit_mem_ea(ctx, base, disp);

            if (ins->ops[0].kind == MOP_IMM) {
                uint32_t v = (sz == 1u) ? (uint32_t)(uint8_t)ins->ops[0].u.imm
                           : (sz == 2u) ? (uint32_t)(uint16_t)ins->ops[0].u.imm
                                        : (uint32_t)ins->ops[0].u.imm;
                M68kEa src = ea_imm(v);
                enc_move(ctx, sz, &src, &ea);
            } else {
                M68kEa src = ea_preg(ins->ops[0].u.preg);
                enc_move(ctx, sz, &src, &ea);
            }
            return true;
        }

        case MI_T2_LD_IDX: {
            MPReg d     = ins->ops[0].u.preg;
            MPReg base  = ins->ops[1].u.preg;
            MPReg idx   = ins->ops[2].u.preg;
            uint8_t sh  = (uint8_t)((uint32_t)ins->ops[3].u.imm & 3u);
            bool no_ext = ((ins->aux_id & 2u) != 0u);
            uint8_t an  = 0u;
            if (m68k_is_a_reg(base)) {
                an = m68k_anum(base);
            } else {
                M68kEa src_b = ea_dn(m68k_dnum(base));
                enc_movea_l(ctx, &src_b, 0u);
            }
            M68kEa ea = ea_index(an, idx, sh);

            if (m68k_is_fp_preg(d)) {
                uint8_t fmt = (ins->width == 8u) ? M68K_FPFMT_D : M68K_FPFMT_S;
                uint8_t fb  = (ins->width == 8u) ? 8u : 4u;
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, fmt, fb, &ea, m68k_fpnum(d));
            } else if (m68k_is_a_reg(d)) {
                enc_movea_l(ctx, &ea, m68k_anum(d));
            } else {
                uint8_t dn = m68k_dnum(d);
                M68kEa dst = ea_dn(dn);
                if (ins->width == 1u) {
                    if (!ins->is_signed && !no_ext && d != idx) enc_moveq(ctx, 0, dn);
                    enc_move(ctx, 1u, &ea, &dst);
                    if (ins->is_signed && !no_ext) enc_extb_l(ctx, dn);
                    else if (!ins->is_signed && !no_ext && d == idx) enc_alu_l_imm_dn(ctx, 0x0280u, 255u, dn);
                } else if (ins->width == 2u) {
                    if (!ins->is_signed && !no_ext && d != idx) enc_moveq(ctx, 0, dn);
                    enc_move(ctx, 2u, &ea, &dst);
                    if (ins->is_signed && !no_ext) enc_ext_l(ctx, dn);
                    else if (!ins->is_signed && !no_ext && d == idx) enc_alu_l_imm_dn(ctx, 0x0280u, 65535u, dn);
                } else {
                    enc_move(ctx, 4u, &ea, &dst);
                }
            }
            return true;
        }

        case MI_T2_ST_IDX: {
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            uint8_t sh = (uint8_t)((uint32_t)ins->ops[3].u.imm & 3u);
            uint8_t an = 0u;
            if (m68k_is_a_reg(base)) {
                an = m68k_anum(base);
            } else {
                M68kEa src_b = ea_dn(m68k_dnum(base));
                enc_movea_l(ctx, &src_b, 0u);
            }
            M68kEa ea = ea_index(an, idx, sh);

            if (ins->ops[0].kind == MOP_IMM) {
                uint8_t sz = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
                uint32_t v = (sz == 1u) ? (uint32_t)(uint8_t)ins->ops[0].u.imm
                           : (sz == 2u) ? (uint32_t)(uint16_t)ins->ops[0].u.imm
                                        : (uint32_t)ins->ops[0].u.imm;
                M68kEa src = ea_imm(v);
                enc_move(ctx, sz, &src, &ea);
            } else {
                MPReg s = ins->ops[0].u.preg;
                if (m68k_is_fp_preg(s)) {
                    uint8_t fmt = (ins->width == 8u) ? M68K_FPFMT_D : M68K_FPFMT_S;
                    uint8_t fb  = (ins->width == 8u) ? 8u : 4u;
                    enc_fpu_fp_to_ea(ctx, fmt, fb, m68k_fpnum(s), &ea);
                } else {
                    uint8_t sz = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
                    M68kEa src = ea_preg(s);
                    enc_move(ctx, sz, &src, &ea);
                }
            }
            return true;
        }

        case MI_T2_VLD: {
            MPReg d      = ins->ops[0].u.preg;
            MPReg base   = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t fmt  = (ins->width == 8u) ? M68K_FPFMT_D : M68K_FPFMT_S;
            uint8_t fb   = (ins->width == 8u) ? 8u : 4u;
            M68kEa ea    = emit_mem_ea(ctx, base, disp);
            enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, fmt, fb, &ea, m68k_fpnum(d));
            return true;
        }

        case MI_T2_VST: {
            MPReg s      = ins->ops[0].u.preg;
            MPReg base   = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t fmt  = (ins->width == 8u) ? M68K_FPFMT_D : M68K_FPFMT_S;
            uint8_t fb   = (ins->width == 8u) ? 8u : 4u;
            M68kEa ea    = emit_mem_ea(ctx, base, disp);
            enc_fpu_fp_to_ea(ctx, fmt, fb, m68k_fpnum(s), &ea);
            return true;
        }

        case MI_T2_PUSH: {
            if (ins->aux_id == 1u) {
                enc_link_w(ctx, 6u, (int16_t)ins->ops[0].u.imm);
            } else {
                uint16_t mask = (uint16_t)(ins->ops[0].u.imm & 0xFFFFu);
                if (mask != 0u) enc_movem_push_sp(ctx, mask);
            }
            return true;
        }

        case MI_T2_POP: {
            if (ins->aux_id == 1u) {
                enc_unlk(ctx, 6u);
            } else {
                uint16_t mask = (uint16_t)(ins->ops[0].u.imm & 0xFFFFu);
                if (mask != 0u) enc_movem_pop_sp(ctx, mask);
            }
            return true;
        }

        case MI_T2_VPUSH: {
            uint8_t mask = (uint8_t)(ins->ops[0].u.imm & 0xFFu);
            if (mask != 0u) enc_fmovem_push_sp(ctx, mask);
            return true;
        }

        case MI_T2_VPOP: {
            uint8_t mask = (uint8_t)(ins->ops[0].u.imm & 0xFFu);
            if (mask != 0u) enc_fmovem_pop_sp(ctx, mask);
            return true;
        }

        case MI_T2_ADJ_SP: {
            int64_t delta = ins->ops[0].u.imm;
            if (delta != 0) {
                if (delta >= -32768 && delta <= 32767) {
                    M68kEa ea = ea_disp16(7u, (int16_t)delta);
                    enc_lea(ctx, &ea, 7u);
                } else {
                    M68kEa imm = ea_imm((uint32_t)(int32_t)delta);
                    enc_adda_l(ctx, &imm, 7u);
                }
            }
            return true;
        }

        case MI_VA_START: {
            MPReg ap       = ins->ops[0].u.preg;
            int64_t va_off = ins->ops[1].u.imm;
            M68kEa e_ap    = ea_preg(ap);
            enc_movea_l(ctx, &e_ap, 0u);
            if (va_off >= -32768 && va_off <= 32767) {
                M68kEa ea = ea_disp16(6u, (int16_t)va_off);
                enc_lea(ctx, &ea, 1u);
            } else {
                M68kEa e_a6 = ea_an(6u);
                M68kEa imm  = ea_imm((uint32_t)(int32_t)va_off);
                enc_movea_l(ctx, &e_a6, 1u);
                enc_adda_l(ctx, &imm, 1u);
            }
            M68kEa e_a1   = ea_an(1u);
            M68kEa ind_a0 = ea_ind(0u);
            enc_move(ctx, 4u, &e_a1, &ind_a0);
            return true;
        }

        case MI_T2_ADD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg l = ins->ops[1].u.preg;
            MPReg r = ins->ops[2].u.preg;
            if (m68k_is_a_reg(d)) {
                uint8_t da = m68k_anum(d);
                if (d == l) {
                    M68kEa sr = ea_preg(r);
                    enc_adda_l(ctx, &sr, da);
                } else if (d == r) {
                    M68kEa sl = ea_preg(l);
                    enc_adda_l(ctx, &sl, da);
                } else {
                    M68kEa sl = ea_preg(l);
                    M68kEa sr = ea_preg(r);
                    enc_movea_l(ctx, &sl, da);
                    enc_adda_l(ctx, &sr, da);
                }
            } else {
                emit_gp_binop(ctx, M68K_BIN_ADD, d, l, r, true, true);
            }
            return true;
        }

        case MI_T2_ADDI: {
            MPReg d     = ins->ops[0].u.preg;
            MPReg s     = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (m68k_is_a_reg(d) && m68k_is_a_reg(s)) {
                uint8_t da = m68k_anum(d);
                uint8_t sa = m68k_anum(s);
                if (imm == 0) {
                    if (d != s) {
                        M68kEa es = ea_an(sa);
                        enc_movea_l(ctx, &es, da);
                    }
                } else if (imm >= -32768 && imm <= 32767) {
                    M68kEa ea = ea_disp16(sa, (int16_t)imm);
                    enc_lea(ctx, &ea, da);
                } else {
                    if (d != s) {
                        M68kEa es = ea_an(sa);
                        enc_movea_l(ctx, &es, da);
                    }
                    M68kEa ei = ea_imm((uint32_t)(int32_t)imm);
                    enc_adda_l(ctx, &ei, da);
                }
            } else if (!m68k_is_a_reg(d) && m68k_is_a_reg(s) && imm != 0 &&
                       imm >= -32768 && imm <= 32767) {
                M68kEa ea   = ea_disp16(m68k_anum(s), (int16_t)imm);
                M68kEa e_a0 = ea_an(0u);
                M68kEa e_d  = ea_dn(m68k_dnum(d));
                enc_lea(ctx, &ea, 0u);
                enc_move(ctx, 4u, &e_a0, &e_d);
            } else {
                if (d != s) {
                    M68kEa es = ea_preg(s);
                    if (m68k_is_a_reg(d)) {
                        enc_movea_l(ctx, &es, m68k_anum(d));
                    } else {
                        M68kEa ed = ea_dn(m68k_dnum(d));
                        enc_move(ctx, 4u, &es, &ed);
                    }
                }
                if (imm != 0) {
                    if (m68k_is_a_reg(d)) {
                        M68kEa ei = ea_imm((uint32_t)(int32_t)imm);
                        enc_adda_l(ctx, &ei, m68k_anum(d));
                    } else {
                        enc_alu_l_imm_dn(ctx, 0x0680u, (uint32_t)(int32_t)imm, m68k_dnum(d));
                    }
                }
            }
            return true;
        }

        case MI_T2_SUB:
            emit_gp_binop(ctx, M68K_BIN_SUB, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true, false);
            return true;

        case MI_T2_MUL:
            emit_gp_binop(ctx, M68K_BIN_MULS, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            return true;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg;
            MPReg dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg;
            MPReg rhs = ins->ops[3].u.preg;
            M68kEa e_rhs   = ea_preg(rhs);
            M68kEa push_sp = ea_predec(7u);
            M68kEa pop_sp  = ea_postinc(7u);
            enc_move(ctx, 4u, &e_rhs, &push_sp);
            if (dlo != lhs) {
                M68kEa e_lhs = ea_preg(lhs);
                M68kEa e_dlo = ea_dn(m68k_dnum(dlo));
                enc_move(ctx, 4u, &e_lhs, &e_dlo);
            }
            enc_mul_wide_l(ctx, ins->is_signed, &pop_sp, m68k_dnum(dhi), m68k_dnum(dlo));
            return true;
        }

        case MI_T2_DIV: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MPReg rhs = ins->ops[2].u.preg;
            uint8_t dn = m68k_dnum(d);
            if (d == rhs && d != lhs) {
                M68kEa e_rhs   = ea_preg(rhs);
                M68kEa e_lhs   = ea_preg(lhs);
                M68kEa e_dst   = ea_dn(dn);
                M68kEa push_sp = ea_predec(7u);
                M68kEa pop_sp  = ea_postinc(7u);
                enc_move(ctx, 4u, &e_rhs, &push_sp);
                enc_move(ctx, 4u, &e_lhs, &e_dst);
                enc_div_l(ctx, ins->is_signed, &pop_sp, dn);
            } else {
                if (d != lhs) {
                    M68kEa e_lhs = ea_preg(lhs);
                    M68kEa e_dst = ea_dn(dn);
                    enc_move(ctx, 4u, &e_lhs, &e_dst);
                }
                M68kEa e_rhs = ea_preg(rhs);
                enc_div_l(ctx, ins->is_signed, &e_rhs, dn);
            }
            return true;
        }

        case MI_T2_AND:
            emit_gp_binop(ctx, M68K_BIN_AND, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            return true;

        case MI_T2_ANDI: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg s   = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint8_t dn   = m68k_dnum(d);
            if (d != s) {
                M68kEa es = ea_preg(s);
                M68kEa ed = ea_dn(dn);
                enc_move(ctx, 4u, &es, &ed);
            }
            enc_alu_l_imm_dn(ctx, 0x0280u, imm, dn);
            return true;
        }

        case MI_T2_OR:
            emit_gp_binop(ctx, M68K_BIN_OR, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            return true;

        case MI_T2_ORI: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg s   = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint8_t dn   = m68k_dnum(d);
            if (d != s) {
                M68kEa es = ea_preg(s);
                M68kEa ed = ea_dn(dn);
                enc_move(ctx, 4u, &es, &ed);
            }
            enc_alu_l_imm_dn(ctx, 0x0080u, imm, dn);
            return true;
        }

        case MI_T2_XOR:
            emit_gp_binop(ctx, M68K_BIN_EOR, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            return true;

        case MI_T2_XORI: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg s   = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint8_t dn   = m68k_dnum(d);
            if (d != s) {
                M68kEa es = ea_preg(s);
                M68kEa ed = ea_dn(dn);
                enc_move(ctx, 4u, &es, &ed);
            }
            enc_alu_l_imm_dn(ctx, 0x0A80u, imm, dn);
            return true;
        }

        case MI_T2_SHLI:
            emit_shift_imm(ctx, true, true, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            return true;

        case MI_T2_LSRI:
            emit_shift_imm(ctx, false, true, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            return true;

        case MI_T2_ASRI:
            emit_shift_imm(ctx, false, false, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            return true;

        case MI_T2_SHL:
            emit_shift_reg(ctx, true, true, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_LSR:
            emit_shift_reg(ctx, false, true, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_ASR:
            emit_shift_reg(ctx, false, false, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_T2_EXT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg s    = ins->ops[1].u.preg;
            uint8_t dn = m68k_dnum(d);
            if (d != s) {
                M68kEa es = ea_preg(s);
                M68kEa ed = ea_dn(dn);
                enc_move(ctx, 4u, &es, &ed);
            }
            if (ins->width == 1u) {
                if (ins->is_signed) enc_extb_l(ctx, dn);
                else                enc_alu_l_imm_dn(ctx, 0x0280u, 255u, dn);
            } else if (ins->width == 2u) {
                if (ins->is_signed) enc_ext_l(ctx, dn);
                else                enc_alu_l_imm_dn(ctx, 0x0280u, 65535u, dn);
            }
            return true;
        }

        case MI_T2_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MPReg rhs = ins->ops[2].u.preg;
            MCond cc  = ins->ops[3].u.cond;
            uint8_t dn = m68k_dnum(d);
            M68kEa e_rhs = ea_preg(rhs);
            enc_alu_l_ea_dn(ctx, 0xB080u, &e_rhs, m68k_dnum(lhs));
            enc_scc(ctx, m68k_cond_code(cc), dn);
            enc_alu_l_imm_dn(ctx, 0x0280u, 1u, dn);
            return true;
        }

        case MI_T2_CMPI_SET: {
            MPReg d     = ins->ops[0].u.preg;
            MPReg lhs   = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            MCond cc    = ins->ops[3].u.cond;
            uint8_t dn  = m68k_dnum(d);
            if (imm == 0) {
                bool can_elide = (ctx->cc_reg == lhs) &&
                                 (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_MI || cc == MCOND_PL ||
                                  (ctx->cc_v_zero && (cc == MCOND_LT || cc == MCOND_LE || cc == MCOND_GT || cc == MCOND_GE)));
                if (!can_elide) {
                    M68kEa e_lhs = ea_preg(lhs);
                    enc_tst_l(ctx, &e_lhs);
                }
            } else {
                enc_alu_l_imm_dn(ctx, 0x0C80u, (uint32_t)(int32_t)imm, m68k_dnum(lhs));
            }
            enc_scc(ctx, m68k_cond_code(cc), dn);
            enc_alu_l_imm_dn(ctx, 0x0280u, 1u, dn);
            return true;
        }

        case MI_T2_SELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            M68kEa e_d = ea_preg(d);
            if (tv == fv) {
                if (d != tv) {
                    M68kEa e_tv = ea_preg(tv);
                    enc_move(ctx, 4u, &e_tv, &e_d);
                }
                return true;
            }
            M68kEa e_cond = ea_preg(cond);
            M68kEa e_tv   = ea_preg(tv);
            M68kEa e_fv   = ea_preg(fv);
            if (d == tv) {
                if (ctx->cc_reg != cond) enc_tst_l(ctx, &e_cond);
                uint64_t p_done = enc_bcc_local(ctx, M68K_CC_NE);
                enc_move(ctx, 4u, &e_fv, &e_d);
                patch_local_branch(ctx, p_done, cur_pos(ctx));
            } else if (d == fv) {
                if (ctx->cc_reg != cond) enc_tst_l(ctx, &e_cond);
                uint64_t p_done = enc_bcc_local(ctx, M68K_CC_EQ);
                enc_move(ctx, 4u, &e_tv, &e_d);
                patch_local_branch(ctx, p_done, cur_pos(ctx));
            } else if (d != cond) {
                enc_move(ctx, 4u, &e_fv, &e_d);
                enc_tst_l(ctx, &e_cond);
                uint64_t p_done = enc_bcc_local(ctx, M68K_CC_EQ);
                enc_move(ctx, 4u, &e_tv, &e_d);
                patch_local_branch(ctx, p_done, cur_pos(ctx));
            } else {
                if (ctx->cc_reg != cond) enc_tst_l(ctx, &e_cond);
                uint64_t p_false = enc_bcc_local(ctx, M68K_CC_EQ);
                enc_move(ctx, 4u, &e_tv, &e_d);
                uint64_t p_done  = enc_bcc_local(ctx, M68K_CC_T);
                patch_local_branch(ctx, p_false, cur_pos(ctx));
                enc_move(ctx, 4u, &e_fv, &e_d);
                patch_local_branch(ctx, p_done, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_FSELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            M68kEa e_cond = ea_preg(cond);
            enc_tst_l(ctx, &e_cond);
            uint64_t p_false = enc_bcc_local(ctx, M68K_CC_EQ);
            if (d != tv) enc_fpu_rr(ctx, M68K_FPOP_FMOVE, m68k_fpnum(tv), m68k_fpnum(d));
            uint64_t p_done  = enc_bcc_local(ctx, M68K_CC_T);
            patch_local_branch(ctx, p_false, cur_pos(ctx));
            if (d != fv) enc_fpu_rr(ctx, M68K_FPOP_FMOVE, m68k_fpnum(fv), m68k_fpnum(d));
            patch_local_branch(ctx, p_done, cur_pos(ctx));
            return true;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) enc_fpu_rr(ctx, M68K_FPOP_FMOVE, m68k_fpnum(s), m68k_fpnum(d));
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d       = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t w     = (ins->width == 8u) ? 8u : 4u;
            uint64_t mask_bits = (w == 4u) ? (bits & UINT64_C(0xFFFFFFFF)) : bits;
            if (mask_bits == 0u) {
                M68kEa zero = ea_imm(0u);
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, M68K_FPFMT_L, 4u, &zero, m68k_fpnum(d));
                return true;
            }
            enc_lea_cpool_a0(ctx, w, bits);
            M68kEa ind_a0 = ea_ind(0u);
            uint8_t fmt   = (w == 8u) ? M68K_FPFMT_D : M68K_FPFMT_S;
            enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, fmt, w, &ind_a0, m68k_fpnum(d));
            return true;
        }

        case MI_T2_VMOV_G2S: {
            M68kEa src = ea_preg(ins->ops[1].u.preg);
            enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, M68K_FPFMT_S, 4u, &src, m68k_fpnum(ins->ops[0].u.preg));
            return true;
        }

        case MI_T2_VMOV_S2G: {
            M68kEa dst = ea_preg(ins->ops[0].u.preg);
            enc_fpu_fp_to_ea(ctx, M68K_FPFMT_S, 4u, m68k_fpnum(ins->ops[1].u.preg), &dst);
            return true;
        }

        case MI_T2_FADD:
            emit_fp_binop(ctx, (ins->width == 8u) ? M68K_FPOP_FDADD : M68K_FPOP_FSADD,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true);
            return true;

        case MI_T2_FSUB:
            emit_fp_binop(ctx, (ins->width == 8u) ? M68K_FPOP_FDSUB : M68K_FPOP_FSSUB,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false);
            return true;

        case MI_T2_FMUL:
            emit_fp_binop(ctx, (ins->width == 8u) ? M68K_FPOP_FDMUL : M68K_FPOP_FSMUL,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true);
            return true;

        case MI_T2_FDIV:
            emit_fp_binop(ctx, (ins->width == 8u) ? M68K_FPOP_FDDIV : M68K_FPOP_FSDIV,
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false);
            return true;

        case MI_T2_FNEG:
            enc_fpu_rr(ctx, M68K_FPOP_FNEG, m68k_fpnum(ins->ops[1].u.preg), m68k_fpnum(ins->ops[0].u.preg));
            return true;

        case MI_T2_FABS:
            enc_fpu_rr(ctx, M68K_FPOP_FABS, m68k_fpnum(ins->ops[1].u.preg), m68k_fpnum(ins->ops[0].u.preg));
            return true;

        case MI_T2_FSQRT:
            enc_fpu_rr(ctx, (ins->width == 8u) ? M68K_FPOP_FDSQRT : M68K_FPOP_FSSQRT,
                       m68k_fpnum(ins->ops[1].u.preg), m68k_fpnum(ins->ops[0].u.preg));
            return true;

        case MI_T2_FCVT_F2F:
            enc_fpu_rr(ctx, (ins->width == 8u) ? M68K_FPOP_FDMOVE : M68K_FPOP_FSMOVE,
                       m68k_fpnum(ins->ops[1].u.preg), m68k_fpnum(ins->ops[0].u.preg));
            return true;

        case MI_T2_FCVT_I2F: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg s    = ins->ops[1].u.preg;
            uint8_t df = m68k_fpnum(d);
            uint8_t rnd = (ins->width == 8u) ? M68K_FPOP_FDMOVE : M68K_FPOP_FSMOVE;
            M68kEa e_s  = ea_preg(s);
            if (ins->is_signed) {
                enc_fpu_ea_to_fp(ctx, rnd, M68K_FPFMT_L, 4u, &e_s, df);
            } else {
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FMOVE, M68K_FPFMT_L, 4u, &e_s, df);
                enc_tst_l(ctx, &e_s);
                uint64_t p_pos = enc_bcc_local(ctx, M68K_CC_PL);
                enc_lea_cpool_a0(ctx, 8u, UINT64_C(0x41F0000000000000)); /* 2^32 */
                M68kEa ind_a0 = ea_ind(0u);
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FADD, M68K_FPFMT_D, 8u, &ind_a0, df);
                patch_local_branch(ctx, p_pos, cur_pos(ctx));
                enc_fpu_rr(ctx, rnd, df, df);
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg s    = ins->ops[1].u.preg;
            MPReg tmp  = (s == M68K_FP(7u)) ? M68K_FP(6u) : M68K_FP(7u);
            uint8_t dn = m68k_dnum(d);
            uint8_t sf = m68k_fpnum(s);
            uint8_t tf = m68k_fpnum(tmp);
            M68kEa e_d = ea_dn(dn);
            uint8_t iw = ins->aux_width ? ins->aux_width : 4u;
            uint32_t mode = ins->aux_id; /* 0=undef/wrap, 1=sat, 2=trap */

            double lo_bound = 0.0, hi_excl = 0.0;
            uint32_t sat_lo = 0u, sat_hi = 0u;
            if (ins->is_signed) {
                if (iw == 1u)      { lo_bound = -128.0;        hi_excl = 128.0;        sat_lo = 0xFFFFFF80u; sat_hi = 0x7Fu; }
                else if (iw == 2u) { lo_bound = -32768.0;      hi_excl = 32768.0;      sat_lo = 0xFFFF8000u; sat_hi = 0x7FFFu; }
                else               { lo_bound = -2147483648.0; hi_excl = 2147483648.0; sat_lo = 0x80000000u; sat_hi = 0x7FFFFFFFu; }
            } else {
                lo_bound = 0.0;
                sat_lo   = 0u;
                if (iw == 1u)      { hi_excl = 256.0;        sat_hi = 0xFFu; }
                else if (iw == 2u) { hi_excl = 65536.0;      sat_hi = 0xFFFFu; }
                else               { hi_excl = 4294967296.0; sat_hi = 0xFFFFFFFFu; }
            }

            uint64_t done_patches[4];
            uint32_t n_done = 0u;
            M68kEa ind_a0 = ea_ind(0u);

            if (mode == 1u || mode == 2u) {
                uint64_t lo_bits = 0u, hi_bits = 0u;
                memcpy(&lo_bits, &lo_bound, 8u);
                memcpy(&hi_bits, &hi_excl, 8u);

                enc_fpu_rr(ctx, M68K_FPOP_FCMP, sf, sf);
                uint64_t p_nan = enc_fbcc_local(ctx, M68K_FBPRED_UN);

                enc_fpu_rr(ctx, M68K_FPOP_FINTRZ, sf, tf);

                enc_lea_cpool_a0(ctx, 8u, lo_bits);
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FCMP, M68K_FPFMT_D, 8u, &ind_a0, tf);
                uint64_t p_lo = enc_fbcc_local(ctx, M68K_FBPRED_OLT);

                enc_lea_cpool_a0(ctx, 8u, hi_bits);
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FCMP, M68K_FPFMT_D, 8u, &ind_a0, tf);
                uint64_t p_hi = enc_fbcc_local(ctx, M68K_FBPRED_OGE);

                uint64_t p_ok = enc_bcc_local(ctx, M68K_CC_T);

                /* l_nan */
                patch_local_branch(ctx, p_nan, cur_pos(ctx));
                if (mode == 2u) {
                    enc_illegal(ctx);
                } else {
                    enc_moveq(ctx, 0, dn);
                    done_patches[n_done++] = enc_bcc_local(ctx, M68K_CC_T);
                }

                /* l_lo */
                patch_local_branch(ctx, p_lo, cur_pos(ctx));
                if (mode == 2u) {
                    enc_illegal(ctx);
                } else {
                    int64_t slo = (int64_t)(int32_t)sat_lo;
                    if (slo >= -128 && slo <= 127) {
                        enc_moveq(ctx, (int8_t)slo, dn);
                    } else {
                        M68kEa imm = ea_imm(sat_lo);
                        enc_move(ctx, 4u, &imm, &e_d);
                    }
                    done_patches[n_done++] = enc_bcc_local(ctx, M68K_CC_T);
                }

                /* l_hi */
                patch_local_branch(ctx, p_hi, cur_pos(ctx));
                if (mode == 2u) {
                    enc_illegal(ctx);
                } else {
                    int64_t shi = (int64_t)(int32_t)sat_hi;
                    if (shi >= -128 && shi <= 127) {
                        enc_moveq(ctx, (int8_t)shi, dn);
                    } else {
                        M68kEa imm = ea_imm(sat_hi);
                        enc_move(ctx, 4u, &imm, &e_d);
                    }
                    done_patches[n_done++] = enc_bcc_local(ctx, M68K_CC_T);
                }

                /* l_ok */
                patch_local_branch(ctx, p_ok, cur_pos(ctx));
            } else {
                enc_fpu_rr(ctx, M68K_FPOP_FINTRZ, sf, tf);
            }

            if (ins->is_signed || iw < 4u) {
                enc_fpu_fp_to_ea(ctx, M68K_FPFMT_L, 4u, tf, &e_d);
            } else {
                enc_lea_cpool_a0(ctx, 8u, UINT64_C(0x41E0000000000000)); /* 2^31 */
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FCMP, M68K_FPFMT_D, 8u, &ind_a0, tf);
                uint64_t p_big = enc_fbcc_local(ctx, M68K_FBPRED_OGE);
                enc_fpu_fp_to_ea(ctx, M68K_FPFMT_L, 4u, tf, &e_d);
                done_patches[n_done++] = enc_bcc_local(ctx, M68K_CC_T);

                patch_local_branch(ctx, p_big, cur_pos(ctx));
                enc_fpu_ea_to_fp(ctx, M68K_FPOP_FSUB, M68K_FPFMT_D, 8u, &ind_a0, tf);
                enc_fpu_fp_to_ea(ctx, M68K_FPFMT_L, 4u, tf, &e_d);
                enc_alu_l_imm_dn(ctx, 0x0A80u, 0x80000000u, dn);
            }

            uint64_t done_pos = cur_pos(ctx);
            for (uint32_t k = 0u; k < n_done; ++k) {
                patch_local_branch(ctx, done_patches[k], done_pos);
            }
            return true;
        }

        case MI_T2_FCMP_SET: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg a    = ins->ops[1].u.preg;
            MPReg b    = ins->ops[2].u.preg;
            uint8_t dn = m68k_dnum(d);
            enc_fpu_rr(ctx, M68K_FPOP_FCMP, m68k_fpnum(b), m68k_fpnum(a));
            uint64_t p_true = enc_fbcc_local(ctx, m68k_fbr_pred(ins->aux_id));
            enc_moveq(ctx, 0, dn);
            uint64_t p_done = enc_bcc_local(ctx, M68K_CC_T);
            patch_local_branch(ctx, p_true, cur_pos(ctx));
            enc_moveq(ctx, 1, dn);
            patch_local_branch(ctx, p_done, cur_pos(ctx));
            return true;
        }

        case MI_T2_DMB:
            enc_nop(ctx);
            return true;

        case MI_T2_ATOMIC_LD: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg p    = ins->ops[1].u.preg;
            uint8_t dn = m68k_dnum(d);
            M68kEa e_p    = ea_preg(p);
            M68kEa ind_a0 = ea_ind(0u);
            M68kEa e_d    = ea_dn(dn);
            enc_movea_l(ctx, &e_p, 0u);
            if (ins->width == 1u) {
                enc_moveq(ctx, 0, dn);
                enc_move(ctx, 1u, &ind_a0, &e_d);
            } else if (ins->width == 2u) {
                enc_moveq(ctx, 0, dn);
                enc_move(ctx, 2u, &ind_a0, &e_d);
            } else {
                enc_move(ctx, 4u, &ind_a0, &e_d);
            }
            return true;
        }

        case MI_T2_ATOMIC_ST: {
            MPReg v    = ins->ops[0].u.preg;
            MPReg p    = ins->ops[1].u.preg;
            uint8_t sz = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
            M68kEa e_p    = ea_preg(p);
            M68kEa e_v    = ea_preg(v);
            M68kEa ind_a0 = ea_ind(0u);
            enc_movea_l(ctx, &e_p, 0u);
            enc_move(ctx, sz, &e_v, &ind_a0);
            return true;
        }

        case MI_T2_ATOMIC_RMW: {
            MPReg d_old  = ins->ops[0].u.preg;
            MPReg ptr    = ins->ops[1].u.preg;
            MPReg val    = ins->ops[2].u.preg;
            uint32_t rop = ins->aux_id;
            uint8_t sz   = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
            MPReg t1     = pick_tmp_d(d_old, MREG_NONE, MREG_NONE);
            MPReg t2     = pick_tmp_d(d_old, t1, MREG_NONE);
            uint8_t on   = m68k_dnum(d_old);
            uint8_t t1n  = m68k_dnum(t1);
            uint8_t t2n  = m68k_dnum(t2);

            M68kEa e_ptr   = ea_preg(ptr);
            M68kEa e_val   = ea_preg(val);
            M68kEa e_on    = ea_dn(on);
            M68kEa e_t1    = ea_dn(t1n);
            M68kEa e_t2    = ea_dn(t2n);
            M68kEa e_a1    = ea_an(1u);
            M68kEa ind_a0  = ea_ind(0u);
            M68kEa push_sp = ea_predec(7u);
            M68kEa pop_sp  = ea_postinc(7u);

            enc_movea_l(ctx, &e_ptr, 0u);
            enc_movea_l(ctx, &e_val, 1u);
            enc_move(ctx, 4u, &e_t1, &push_sp);
            enc_move(ctx, 4u, &e_t2, &push_sp);
            enc_move(ctx, 4u, &e_a1, &e_t1);
            if (sz < 4u) enc_moveq(ctx, 0, on);
            enc_move(ctx, sz, &ind_a0, &e_on);

            uint64_t loop_pos = cur_pos(ctx);
            enc_move(ctx, 4u, &e_on, &e_t2);

            switch (rop) {
                case PIR_RMW_XCHG: enc_move(ctx, 4u, &e_t1, &e_t2);             break;
                case PIR_RMW_ADD:  enc_alu_l_ea_dn(ctx, 0xD080u, &e_t1, t2n);   break;
                case PIR_RMW_SUB:  enc_alu_l_ea_dn(ctx, 0x9080u, &e_t1, t2n);   break;
                case PIR_RMW_AND:  enc_alu_l_ea_dn(ctx, 0xC080u, &e_t1, t2n);   break;
                case PIR_RMW_OR:   enc_alu_l_ea_dn(ctx, 0x8080u, &e_t1, t2n);   break;
                case PIR_RMW_XOR:  enc_eor_l_dd(ctx, t1n, t2n);                 break;
                default:           break;
            }

            enc_cas(ctx, sz, on, t2n, &ind_a0);
            uint64_t p_loop = enc_bcc_local(ctx, M68K_CC_NE);
            patch_local_branch(ctx, p_loop, loop_pos);

            enc_move(ctx, 4u, &pop_sp, &e_t2);
            enc_move(ctx, 4u, &pop_sp, &e_t1);
            if (sz == 1u)      enc_alu_l_imm_dn(ctx, 0x0280u, 255u, on);
            else if (sz == 2u) enc_alu_l_imm_dn(ctx, 0x0280u, 65535u, on);
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg;
            MPReg d_ok  = ins->ops[1].u.preg;
            MPReg ptr   = ins->ops[2].u.preg;
            MPReg exp   = ins->ops[3].u.preg;
            MPReg des   = ins->ops[4].u.preg;
            uint8_t sz  = (ins->width == 1u) ? 1u : (ins->width == 2u) ? 2u : 4u;
            MPReg t1    = pick_tmp_d(d_old, d_ok, MREG_NONE);
            uint8_t on  = m68k_dnum(d_old);
            uint8_t okn = m68k_dnum(d_ok);
            uint8_t t1n = m68k_dnum(t1);

            M68kEa e_ptr   = ea_preg(ptr);
            M68kEa e_des   = ea_preg(des);
            M68kEa e_exp   = ea_preg(exp);
            M68kEa e_on    = ea_dn(on);
            M68kEa e_t1    = ea_dn(t1n);
            M68kEa e_a1    = ea_an(1u);
            M68kEa ind_a0  = ea_ind(0u);
            M68kEa push_sp = ea_predec(7u);
            M68kEa pop_sp  = ea_postinc(7u);

            enc_movea_l(ctx, &e_ptr, 0u);
            enc_movea_l(ctx, &e_des, 1u);
            if (d_old != exp) enc_move(ctx, 4u, &e_exp, &e_on);
            enc_move(ctx, 4u, &e_t1, &push_sp);
            enc_move(ctx, 4u, &e_a1, &e_t1);
            enc_cas(ctx, sz, on, t1n, &ind_a0);
            enc_scc(ctx, M68K_CC_EQ, okn);
            enc_alu_l_imm_dn(ctx, 0x0280u, 1u, okn);
            enc_move(ctx, 4u, &pop_sp, &e_t1);
            if (sz == 1u)      enc_alu_l_imm_dn(ctx, 0x0280u, 255u, on);
            else if (sz == 2u) enc_alu_l_imm_dn(ctx, 0x0280u, 65535u, on);
            return true;
        }

        case MI_T2_B:
            enc_bcc_block(ctx, M68K_CC_T, m68k_redir(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_T2_BC: {
            M68kEa e_rhs = ea_preg(ins->ops[1].u.preg);
            enc_alu_l_ea_dn(ctx, 0xB080u, &e_rhs, m68k_dnum(ins->ops[0].u.preg));
            enc_bcc_block(ctx, m68k_cond_code(ins->ops[2].u.cond),
                          m68k_redir(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BCI: {
            MPReg lhs   = ins->ops[0].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            MCond cc    = ins->ops[2].u.cond;
            uint32_t dst = m68k_redir(ctx, ins->ops[3].u.block_id);
            if (imm == 0) {
                bool can_elide = (ctx->cc_reg == lhs) &&
                                 (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_MI || cc == MCOND_PL ||
                                  (ctx->cc_v_zero && (cc == MCOND_LT || cc == MCOND_LE || cc == MCOND_GT || cc == MCOND_GE)));
                if (!can_elide) {
                    M68kEa e_lhs = ea_preg(lhs);
                    enc_tst_l(ctx, &e_lhs);
                }
            } else {
                enc_alu_l_imm_dn(ctx, 0x0C80u, (uint32_t)(int32_t)imm, m68k_dnum(lhs));
            }
            enc_bcc_block(ctx, m68k_cond_code(cc), dst);
            return true;
        }

        case MI_T2_FBC: {
            MPReg a      = ins->ops[0].u.preg;
            MPReg b      = ins->ops[1].u.preg;
            uint32_t dst = m68k_redir(ctx, ins->ops[2].u.block_id);
            enc_fpu_rr(ctx, M68K_FPOP_FCMP, m68k_fpnum(b), m68k_fpnum(a));
            enc_fbcc_block(ctx, m68k_fbr_pred(ins->aux_id), dst);
            return true;
        }

        case MI_T2_BR_NZ: {
            MPReg r = ins->ops[0].u.preg;
            if (ctx->cc_reg != r) {
                M68kEa e_r = ea_preg(r);
                enc_tst_l(ctx, &e_r);
            }
            enc_bcc_block(ctx, M68K_CC_NE, m68k_redir(ctx, ins->ops[1].u.block_id));
            return true;
        }

        case MI_T2_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            if (ctx->cc_reg != r) {
                M68kEa e_r = ea_preg(r);
                enc_tst_l(ctx, &e_r);
            }
            enc_bcc_block(ctx, M68K_CC_EQ, m68k_redir(ctx, ins->ops[1].u.block_id));
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            M68kEa ea    = ea_abs32_reloc(sym, 0);
            enc_jsr(ctx, &ea);
            return true;
        }

        case MI_T2_CALL_IND: {
            M68kEa e_fn   = ea_preg(ins->ops[0].u.preg);
            M68kEa ind_a0 = ea_ind(0u);
            enc_movea_l(ctx, &e_fn, 0u);
            enc_jsr(ctx, &ind_a0);
            return true;
        }

        case MI_T2_SWITCH_TBL: {
            MPReg idx     = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            if (jtid >= ctx->jt_count) return false;
            M68kEa jt_ea  = ea_abs32_reloc(ctx->jt_syms[jtid], 0);
            M68kEa idx_ea = ea_index(0u, idx, 2u); /* 0(%a0, %idx.l*4) */
            M68kEa ind_a0 = ea_ind(0u);
            enc_lea(ctx, &jt_ea, 0u);
            enc_movea_l(ctx, &idx_ea, 0u);
            enc_jmp(ctx, &ind_a0);
            return true;
        }

        case MI_T2_RET:
            enc_rts(ctx);
            return true;

        case MI_T2_TRAP:
            enc_illegal(ctx);
            return true;

        default:
            return false;
    }
}

/* =========================================================================
 * Condition-Code Tracking & Memory-Operand Folding (parity with m68k_asm.c)
 * ========================================================================= */

static void m68k_update_cc(M68kEncCtx *ctx, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;
        case MI_T2_LI:
        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d) && !m68k_is_fp_preg(d)) {
                if (ins->op == MI_T2_MOV && ins->ops[1].u.preg == d) return;
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            }
            return;
        }
        case MI_T2_LD: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return;
            if (ins->width == 4u || (ins->is_signed && (ins->aux_id & 2u) == 0u)) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            } else {
                ctx->cc_reg    = MREG_NONE;
                ctx->cc_v_zero = false;
            }
            return;
        }
        case MI_T2_AND: case MI_T2_ANDI:
        case MI_T2_OR:  case MI_T2_ORI:
        case MI_T2_XOR: case MI_T2_XORI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d)) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            } else {
                ctx->cc_reg    = MREG_NONE;
                ctx->cc_v_zero = false;
            }
            return;
        }
        case MI_T2_ADD: case MI_T2_SUB: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return;
            ctx->cc_reg    = d;
            ctx->cc_v_zero = false;
            return;
        }
        case MI_T2_ADDI: {
            MPReg d     = ins->ops[0].u.preg;
            MPReg s     = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (m68k_is_a_reg(d)) return;
            if (m68k_is_a_reg(s) && imm != 0 && imm >= -32768 && imm <= 32767) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
                return;
            }
            if (imm == 0 && d == s) return;
            ctx->cc_reg    = d;
            ctx->cc_v_zero = (imm == 0) || (ins->aux_id == 1u);
            return;
        }
        case MI_T2_ST:
        case MI_T2_ST_IDX:
            ctx->cc_reg    = MREG_NONE;
            ctx->cc_v_zero = false;
            return;
        case MI_T2_ADJ_SP:
            return;
        default:
            ctx->cc_reg    = MREG_NONE;
            ctx->cc_v_zero = false;
            return;
    }
}

static bool m68k_is_scratch_d(MPReg r) {
    return r == M68K_D5 || r == M68K_D6 || r == M68K_D7;
}

static bool m68k_scratch_dead_after(const MBlock *blk, uint32_t pos, MPReg r) {
    if (!m68k_is_scratch_d(r)) return false;
    for (uint32_t k = pos + 1u; k < blk->insts.len; ++k) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_use && ins->ops[o].u.preg == r) {
                return false;
            }
        }
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_def && ins->ops[o].u.preg == r) {
                return true;
            }
        }
    }
    return true;
}

static bool m68k_try_fold_mem_pair(M68kEncCtx *ctx, const MFunc *mf, const MBlock *blk,
                                   uint32_t j, const MInst *ld, const MInst *nx, bool *out_ok) {
    if (ld->op != MI_T2_LD || ld->width != 4u || (ld->aux_id & 1u) != 0u) return false;
    MPReg sc     = ld->ops[0].u.preg;
    MPReg base   = ld->ops[1].u.preg;
    int64_t disp = ld->ops[2].u.imm;
    if (!m68k_is_scratch_d(sc) || !m68k_is_a_reg(base)) return false;
    if (disp < -32768 || disp > 32767) return false;

    uint8_t ba = m68k_anum(base);
    M68kEa ea  = (disp == 0) ? ea_ind(ba) : ea_disp16(ba, (int16_t)disp);

    /* Case 1: load pointer into scratch, then use as base of LD/ST/LD_IDX/ST_IDX */
    if ((nx->op == MI_T2_LD || nx->op == MI_T2_ST ||
         nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == sc &&
        !(nx->op == MI_T2_ST && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == sc) &&
        !(nx->op == MI_T2_ST_IDX && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == sc) &&
        !((nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
          nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == sc) &&
        (((nx->op == MI_T2_LD || nx->op == MI_T2_LD_IDX) && nx->ops[0].u.preg == sc) ||
         m68k_scratch_dead_after(blk, j + 1u, sc))) {
        enc_movea_l(ctx, &ea, 0u);
        MInst folded = *nx;
        folded.ops[1] = mop_preg_use(M68K_A0);
        *out_ok = encode_inst_m68k(ctx, mf, &folded);
        m68k_update_cc(ctx, &folded);
        return true;
    }

    /* Case 2: load scratch, then in-place add/sub/and/or/mul on %dN */
    if ((nx->op == MI_T2_ADD || nx->op == MI_T2_SUB || nx->op == MI_T2_AND ||
         nx->op == MI_T2_OR  || nx->op == MI_T2_MUL) &&
        m68k_scratch_dead_after(blk, j + 1u, sc)) {
        MPReg d = nx->ops[0].u.preg;
        MPReg l = nx->ops[1].u.preg;
        MPReg r = nx->ops[2].u.preg;
        if (!m68k_is_a_reg(d) && d != sc) {
            bool is_comm = (nx->op != MI_T2_SUB);
            if ((d == l && r == sc) || (is_comm && d == r && l == sc)) {
                M68kGpBinKind bk = (nx->op == MI_T2_ADD) ? M68K_BIN_ADD
                                 : (nx->op == MI_T2_SUB) ? M68K_BIN_SUB
                                 : (nx->op == MI_T2_AND) ? M68K_BIN_AND
                                 : (nx->op == MI_T2_OR)  ? M68K_BIN_OR : M68K_BIN_MULS;
                enc_gp_bin_step(ctx, bk, &ea, m68k_dnum(d));
                ctx->cc_reg    = (nx->op == MI_T2_MUL) ? MREG_NONE : d;
                ctx->cc_v_zero = (nx->op == MI_T2_AND || nx->op == MI_T2_OR);
                *out_ok = true;
                return true;
            }
        }
    }

    /* Case 3: load scratch, then cmp.l scratch, %dN; b<cc> */
    if (nx->op == MI_T2_BC && nx->ops[1].u.preg == sc && nx->ops[0].u.preg != sc &&
        !m68k_is_a_reg(nx->ops[0].u.preg) && m68k_scratch_dead_after(blk, j + 1u, sc)) {
        enc_alu_l_ea_dn(ctx, 0xB080u, &ea, m68k_dnum(nx->ops[0].u.preg));
        enc_bcc_block(ctx, m68k_cond_code(nx->ops[2].u.cond),
                      m68k_redir(ctx, nx->ops[3].u.block_id));
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;
        *out_ok = true;
        return true;
    }

    /* Case 4: load scratch, then tst.l scratch; beq/bne */
    if ((nx->op == MI_T2_BR_Z || nx->op == MI_T2_BR_NZ) &&
        nx->ops[0].u.preg == sc && m68k_scratch_dead_after(blk, j + 1u, sc)) {
        enc_tst_l(ctx, &ea);
        enc_bcc_block(ctx, (nx->op == MI_T2_BR_Z) ? M68K_CC_EQ : M68K_CC_NE,
                      m68k_redir(ctx, nx->ops[1].u.block_id));
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;
        *out_ok = true;
        return true;
    }

    return false;
}

/* =========================================================================
 * CodeEmitter Vtable Implementation
 * ========================================================================= */

static PirObjSymBind m68k_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool m68k_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    M68kEncCtx *ctx = (M68kEncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool m68k_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    M68kEncCtx *ctx       = (M68kEncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;
    memset(&ctx->pool, 0, sizeof(ctx->pool));

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    /* Pre-allocate .rodata jump tables and symbols so MI_T2_SWITCH_TBL can reference them directly. */
    uint32_t  ro_sec  = 0u;
    uint32_t *jt_syms = NULL;
    uint64_t *jt_offs = NULL;
    if (mf->jtables.len > 0u) {
        ro_sec  = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
        jt_syms = (uint32_t *)calloc(mf->jtables.len, sizeof(uint32_t));
        jt_offs = (uint64_t *)calloc(mf->jtables.len, sizeof(uint64_t));
        if (!jt_syms || !jt_offs) abort();
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            pir_obj_sec_align(ctx->obj, ro_sec, 4u);
            jt_offs[j] = ctx->obj->secs[ro_sec].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", mf->fn_index, j);
            jt_syms[j] = pir_obj_define_sym(ctx->obj, jt_name, true, ro_sec, jt_offs[j],
                                            (uint64_t)jt->num_entries * 4u,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            pir_obj_emit_zeros(ctx->obj, ro_sec, (uint64_t)jt->num_entries * 4u);
        }
    }
    ctx->jt_syms  = jt_syms;
    ctx->jt_count = mf->jtables.len;

    /* Align function entry to 2 bytes (m68k instruction word alignment; NOP-padded via 0x4E71). */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, m68k_bind(fn->linkage), PIR_SYM_FUNC);

    uint32_t  nb      = mf->blocks.len;
    uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        blk_off[b]     = cur_pos(ctx);
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        /* Find last two non-NOP instructions for branch inversion / fallthrough elision. */
        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            prev_idx = last_idx;
            last_idx = j;
        }

        bool invert_pair = false;
        MInst inv_br;
        uint32_t inv_fall_tgt = UINT32_MAX;
        memset(&inv_br, 0, sizeof(inv_br));
        if (prev_idx != UINT32_MAX && last_idx != UINT32_MAX &&
            blk->insts.data[last_idx].op == MI_T2_B) {
            const MInst *cbr = &blk->insts.data[prev_idx];
            uint32_t f_tgt   = m68k_redir(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            uint32_t t_tgt   = UINT32_MAX;
            if (cbr->op == MI_T2_BC || cbr->op == MI_T2_BCI) {
                t_tgt = m68k_redir(ctx, cbr->ops[3].u.block_id);
            } else if (cbr->op == MI_T2_BR_Z || cbr->op == MI_T2_BR_NZ) {
                t_tgt = m68k_redir(ctx, cbr->ops[1].u.block_id);
            }
            if (t_tgt != UINT32_MAX &&
                (t_tgt == next_live || (f_tgt <= b && t_tgt > b))) {
                invert_pair  = true;
                inv_br       = *cbr;
                inv_fall_tgt = t_tgt;
                if (inv_br.op == MI_T2_BC || inv_br.op == MI_T2_BCI) {
                    inv_br.ops[2] = mop_cond(m68k_invert_cond(inv_br.ops[2].u.cond));
                    inv_br.ops[3] = mop_block(f_tgt);
                } else if (inv_br.op == MI_T2_BR_Z) {
                    inv_br.op     = MI_T2_BR_NZ;
                    inv_br.ops[1] = mop_block(f_tgt);
                } else if (inv_br.op == MI_T2_BR_NZ) {
                    inv_br.op     = MI_T2_BR_Z;
                    inv_br.ops[1] = mop_block(f_tgt);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (invert_pair && j == prev_idx) {
                ok = encode_inst_m68k(ctx, mf, &inv_br);
                m68k_update_cc(ctx, &inv_br);
                continue;
            }
            if (invert_pair && j == last_idx) {
                if (inv_fall_tgt != next_live) {
                    enc_bcc_block(ctx, M68K_CC_T, inv_fall_tgt);
                }
                continue;
            }

            if (j == last_idx && ins->op == MI_T2_B &&
                m68k_redir(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }

            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj < blk->insts.len) {
                const MInst *nx_eff = (invert_pair && nj == prev_idx) ? &inv_br : &blk->insts.data[nj];
                bool fold_ok = true;
                if (m68k_try_fold_mem_pair(ctx, mf, blk, j, ins, nx_eff, &fold_ok)) {
                    ok = fold_ok;
                    j  = nj;
                    continue;
                }
            }

            ok = encode_inst_m68k(ctx, mf, ins);
            m68k_update_cc(ctx, ins);
        }
    }

    /* Patch intra-function 32-bit PC-relative branch displacements (base = disp_pos = insn_pc + 2). */
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const M68kBranchFixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        int32_t disp = (int32_t)((int64_t)dst - (int64_t)fx->pos);
        pir_obj_patch_u32_be(ctx->obj, fx->sec_idx, fx->pos, (uint32_t)disp);
    }

    /* Populate .rodata jump table entries with R_68K_32 relocations to target block addresses. */
    if (ok && mf->jtables.len > 0u) {
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint32_t tb  = m68k_redir(ctx, jt->targets[e]);
                uint64_t dst = blk_off[tb];
                pir_obj_add_reloc(ctx->obj, ro_sec, jt_offs[j] + (uint64_t)e * 4u,
                                  fn_sym, PIR_REL_ABS32, (int64_t)(dst - fn_start));
            }
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    pir_const_pool_free(&ctx->pool);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(jt_syms);
    free(jt_offs);
    free(blk_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool m68k_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    M68kEncCtx *ctx = (M68kEncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool m68k_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    M68kEncCtx *ctx = (M68kEncCtx *)em->ctx;
    free(ctx->fixups);
    free(ctx->cpool_syms);
    ctx->fixups         = NULL;
    ctx->fix_len        = 0u;
    ctx->fix_cap        = 0u;
    ctx->cpool_syms     = NULL;
    ctx->cpool_syms_cap = 0u;
    return true;
}

void pir_m68k_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_m68k_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    M68kEncCtx *ctx = (M68kEncCtx *)calloc(1u, sizeof(M68kEncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = m68k_obj_emit_header;
    em->emit_function      = m68k_obj_emit_function;
    em->emit_globals       = m68k_obj_emit_globals;
    em->emit_module_footer = m68k_obj_emit_footer;
}

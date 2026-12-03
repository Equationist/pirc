/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * AVR 8-bit / 16-bit-pair (ATmega1280, avr-unknown-elf) Direct ELF32 LE
 * Machine-Code Binary Encoder.
 *
 * Exact MIR opcode and lowering parity with avr_asm.c:
 *   - r1 (__zero_reg__) == 0 at all instruction boundaries (cleared after mul).
 *   - Immediate instructions (ldi/subi/sbci/andi/ori/cpi) only target r16..r31
 *     (pairs 8..15); low pairs stage cleanly through a free high scratch pair.
 *   - Control flow uses short br<cc> within conservative +-60-word range and
 *     relaxes out-of-range conditional branches to inverted br<!cc> + rjmp/jmp.
 *   - 32-bit call/jmp emit two 16-bit LE words with R_AVR_CALL (18).
 *   - Data symbol addresses emit R_AVR_LO8_LDI (6) / R_AVR_HI8_LDI (7);
 *     function and Flash jump-table addresses emit R_AVR_LO8_LDI_PM (12) /
 *     R_AVR_HI8_LDI_PM (13) (Harvard word addresses).
 *   - Flash jump tables live in .text after the function body using
 *     R_AVR_16_PM (5) word-address entries dispatched via elpm + ijmp.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard ELF32 AVR SHT_RELA relocation types (LLVM ELFRelocs/AVR.def) */
#define R_AVR_16          4u
#define R_AVR_16_PM       5u
#define R_AVR_LO8_LDI     6u
#define R_AVR_HI8_LDI     7u
#define R_AVR_LO8_LDI_PM  12u
#define R_AVR_HI8_LDI_PM  13u
#define R_AVR_CALL        18u

/* AVR I/O register addresses */
#define AVR_IO_RAMPZ      0x3Bu
#define AVR_IO_SPL        0x3Du
#define AVR_IO_SPH        0x3Eu
#define AVR_IO_SREG       0x3Fu

typedef enum {
    AVR_BR_EQ = 0, /* breq: brbs 1 (Z==1) */
    AVR_BR_NE,     /* brne: brbc 1 (Z==0) */
    AVR_BR_LO,     /* brlo: brbs 0 (C==1) */
    AVR_BR_SH,     /* brsh: brbc 0 (C==0) */
    AVR_BR_LT,     /* brlt: brbs 4 (S==1) */
    AVR_BR_GE      /* brge: brbc 4 (S==0) */
} AvrBrCond;

typedef enum {
    AVR_FIX_BR7 = 0, /* 16-bit brbs/brbc at pos: 7-bit signed word offset */
    AVR_FIX_RJMP12,  /* 16-bit rjmp at pos: 12-bit signed word offset */
    AVR_FIX_JMP22    /* 32-bit jmp at pos: R_AVR_CALL against local fn anchor */
} AvrFixKind;

typedef struct {
    uint64_t   pos;
    uint32_t   target_b;
    uint16_t   base_op;
    AvrFixKind kind;
} AvrFixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint32_t             cur_blk;
    uint32_t             fn_anchor_sym;
    bool                 has_fn_anchor;
    bool                 use_rjmp;
    const uint32_t      *blk_redir;
    const uint32_t      *blk_word_off;
    const uint32_t      *jt_syms;
    uint32_t             jt_count;
    AvrFixup            *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} AvrEncCtx;

/* =========================================================================
 * Low-level Buffer & Fixup Helpers
 * ========================================================================= */

static inline uint64_t cur_pos(const AvrEncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static inline void emit_u16(AvrEncCtx *ctx, uint16_t w) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, w);
}

static void add_fixup(AvrEncCtx *ctx, uint64_t pos, uint32_t target_b,
                      uint16_t base_op, AvrFixKind kind) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 64u;
        AvrFixup *nf = (AvrFixup *)realloc(ctx->fixups, (size_t)nc * sizeof(AvrFixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    AvrFixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->base_op  = base_op;
    fx->kind     = kind;
}

static uint32_t avr_get_fn_anchor(AvrEncCtx *ctx, uint32_t fn_idx, uint64_t fn_start) {
    if (!ctx->has_fn_anchor) {
        char name[64];
        snprintf(name, sizeof(name), ".Lavr_fn_%u", fn_idx);
        ctx->fn_anchor_sym = pir_obj_define_sym(ctx->obj, name, true, ctx->cur_sec,
                                                fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
        ctx->has_fn_anchor = true;
    }
    return ctx->fn_anchor_sym;
}

static uint32_t redir_blk(const AvrEncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

/* =========================================================================
 * AVR Hardware Instruction Encoders (Little-Endian 16-bit / 32-bit Words)
 * ========================================================================= */

static inline uint16_t avr_fmt_imm8(uint16_t base, uint32_t rd, uint8_t imm) {
    /* OOOO KKKK dddd KKKK (rd in 16..31) */
    uint32_t d = (rd - 16u) & 0x0Fu;
    uint32_t k = (uint32_t)imm;
    return (uint16_t)((uint32_t)base | ((k & 0xF0u) << 4u) | (d << 4u) | (k & 0x0Fu));
}

static inline uint16_t avr_fmt_rr(uint16_t base, uint32_t rd, uint32_t rr) {
    /* OOOO OOr ddddd rrrr (rd, rr in 0..31) */
    uint32_t d = rd & 0x1Fu;
    uint32_t r = rr & 0x1Fu;
    return (uint16_t)((uint32_t)base | ((r & 0x10u) << 5u) | (d << 4u) | (r & 0x0Fu));
}

static inline uint16_t avr_fmt_r1(uint16_t base, uint32_t rd) {
    return (uint16_t)((uint32_t)base | ((rd & 0x1Fu) << 4u));
}

static inline uint16_t avr_fmt_adiw(uint16_t base, uint32_t rd, uint32_t k) {
    /* 1001 011x KKdd KKKK (rd in {24,26,28,30}, k in 0..63) */
    uint32_t dd = ((rd - 24u) >> 1u) & 0x03u;
    uint32_t kk = k & 0x3Fu;
    return (uint16_t)((uint32_t)base | ((kk & 0x30u) << 2u) | (dd << 4u) | (kk & 0x0Fu));
}

static inline uint16_t avr_fmt_io(uint16_t base, uint32_t reg, uint32_t io_addr) {
    /* 1011 xAAr rrrr AAAA (reg in 0..31, io_addr in 0..63) */
    uint32_t r = reg & 0x1Fu;
    uint32_t a = io_addr & 0x3Fu;
    return (uint16_t)((uint32_t)base | ((a & 0x30u) << 5u) | (r << 4u) | (a & 0x0Fu));
}

static inline uint16_t avr_fmt_ldd_std(uint16_t base, uint32_t reg, bool is_y, uint32_t q) {
    /* 10q0 qqx ddddd yqqq (reg in 0..31, q in 0..63, y=1 for Y, y=0 for Z) */
    uint32_t r  = reg & 0x1Fu;
    uint32_t qq = q & 0x3Fu;
    return (uint16_t)((uint32_t)base | ((qq & 0x20u) << 8u) | ((qq & 0x18u) << 7u) |
                      (r << 4u) | (is_y ? 0x0008u : 0x0000u) | (qq & 0x07u));
}

static inline uint16_t avr_br_base(AvrBrCond cond) {
    switch (cond) {
        case AVR_BR_EQ: return 0xF001u; /* brbs 1 */
        case AVR_BR_NE: return 0xF401u; /* brbc 1 */
        case AVR_BR_LO: return 0xF000u; /* brbs 0 */
        case AVR_BR_SH: return 0xF400u; /* brbc 0 */
        case AVR_BR_LT: return 0xF004u; /* brbs 4 */
        case AVR_BR_GE: return 0xF404u; /* brbc 4 */
    }
    return 0xF001u;
}

/* Immediates on r16..r31 */
static inline void enc_ldi(AvrEncCtx *ctx, uint32_t rd, uint8_t k)  { emit_u16(ctx, avr_fmt_imm8(0xE000u, rd, k)); }
static inline void enc_cpi(AvrEncCtx *ctx, uint32_t rd, uint8_t k)  { emit_u16(ctx, avr_fmt_imm8(0x3000u, rd, k)); }
static inline void enc_sbci(AvrEncCtx *ctx, uint32_t rd, uint8_t k) { emit_u16(ctx, avr_fmt_imm8(0x4000u, rd, k)); }
static inline void enc_subi(AvrEncCtx *ctx, uint32_t rd, uint8_t k) { emit_u16(ctx, avr_fmt_imm8(0x5000u, rd, k)); }
static inline void enc_ori(AvrEncCtx *ctx, uint32_t rd, uint8_t k)  { emit_u16(ctx, avr_fmt_imm8(0x6000u, rd, k)); }
static inline void enc_andi(AvrEncCtx *ctx, uint32_t rd, uint8_t k) { emit_u16(ctx, avr_fmt_imm8(0x7000u, rd, k)); }

/* Two-register ALU / data move */
static inline void enc_cpc(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x0400u, rd, rr)); }
static inline void enc_sbc(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x0800u, rd, rr)); }
static inline void enc_add(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x0C00u, rd, rr)); }
static inline void enc_cp(AvrEncCtx *ctx, uint32_t rd, uint32_t rr)  { emit_u16(ctx, avr_fmt_rr(0x1400u, rd, rr)); }
static inline void enc_sub(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x1800u, rd, rr)); }
static inline void enc_adc(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x1C00u, rd, rr)); }
static inline void enc_and(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x2000u, rd, rr)); }
static inline void enc_eor(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x2400u, rd, rr)); }
static inline void enc_or(AvrEncCtx *ctx, uint32_t rd, uint32_t rr)  { emit_u16(ctx, avr_fmt_rr(0x2800u, rd, rr)); }
static inline void enc_mov(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x2C00u, rd, rr)); }
static inline void enc_mul(AvrEncCtx *ctx, uint32_t rd, uint32_t rr) { emit_u16(ctx, avr_fmt_rr(0x9C00u, rd, rr)); }

static inline void enc_clr(AvrEncCtx *ctx, uint32_t rd) { enc_eor(ctx, rd, rd); }
static inline void enc_tst(AvrEncCtx *ctx, uint32_t rd) { enc_and(ctx, rd, rd); }
static inline void enc_lsl(AvrEncCtx *ctx, uint32_t rd) { enc_add(ctx, rd, rd); }
static inline void enc_rol(AvrEncCtx *ctx, uint32_t rd) { enc_adc(ctx, rd, rd); }

/* Register-pair move & word immediate add/sub */
static inline void enc_movw(AvrEncCtx *ctx, uint32_t rd_even, uint32_t rr_even) {
    uint32_t dp = (rd_even >> 1u) & 0x0Fu;
    uint32_t rp = (rr_even >> 1u) & 0x0Fu;
    emit_u16(ctx, (uint16_t)(0x0100u | (dp << 4u) | rp));
}
static inline void enc_adiw(AvrEncCtx *ctx, uint32_t rd, uint32_t k) { emit_u16(ctx, avr_fmt_adiw(0x9600u, rd, k)); }
static inline void enc_sbiw(AvrEncCtx *ctx, uint32_t rd, uint32_t k) { emit_u16(ctx, avr_fmt_adiw(0x9700u, rd, k)); }

/* Single-register ops & stack */
static inline void enc_com(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x9400u, rd)); }
static inline void enc_swap(AvrEncCtx *ctx, uint32_t rd) { emit_u16(ctx, avr_fmt_r1(0x9402u, rd)); }
static inline void enc_inc(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x9403u, rd)); }
static inline void enc_asr(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x9405u, rd)); }
static inline void enc_lsr(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x9406u, rd)); }
static inline void enc_ror(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x9407u, rd)); }
static inline void enc_dec(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x940Au, rd)); }
static inline void enc_push(AvrEncCtx *ctx, uint32_t rr) { emit_u16(ctx, avr_fmt_r1(0x920Fu, rr)); }
static inline void enc_pop(AvrEncCtx *ctx, uint32_t rd)  { emit_u16(ctx, avr_fmt_r1(0x900Fu, rd)); }

/* I/O */
static inline void enc_in(AvrEncCtx *ctx, uint32_t rd, uint32_t io_addr)  { emit_u16(ctx, avr_fmt_io(0xB000u, rd, io_addr)); }
static inline void enc_out(AvrEncCtx *ctx, uint32_t io_addr, uint32_t rr) { emit_u16(ctx, avr_fmt_io(0xB800u, rr, io_addr)); }

/* Loads & Stores */
static inline void enc_ld_x(AvrEncCtx *ctx, uint32_t rd)     { emit_u16(ctx, avr_fmt_r1(0x900Cu, rd)); }
static inline void enc_ld_z_inc(AvrEncCtx *ctx, uint32_t rd) { emit_u16(ctx, avr_fmt_r1(0x9001u, rd)); }
static inline void enc_lpm_z(AvrEncCtx *ctx, uint32_t rd)    { emit_u16(ctx, avr_fmt_r1(0x9004u, rd)); }
static inline void enc_lpm_z_inc(AvrEncCtx *ctx, uint32_t rd){ emit_u16(ctx, avr_fmt_r1(0x9005u, rd)); }
static inline void enc_elpm_z(AvrEncCtx *ctx, uint32_t rd)   { emit_u16(ctx, avr_fmt_r1(0x9006u, rd)); }
static inline void enc_elpm_z_inc(AvrEncCtx *ctx, uint32_t rd){ emit_u16(ctx, avr_fmt_r1(0x9007u, rd)); }
static inline void enc_st_x(AvrEncCtx *ctx, uint32_t rr)     { emit_u16(ctx, avr_fmt_r1(0x920Cu, rr)); }
static inline void enc_st_x_inc(AvrEncCtx *ctx, uint32_t rr) { emit_u16(ctx, avr_fmt_r1(0x920Du, rr)); }
static inline void enc_st_z_inc(AvrEncCtx *ctx, uint32_t rr) { emit_u16(ctx, avr_fmt_r1(0x9201u, rr)); }

static inline void enc_ldd(AvrEncCtx *ctx, uint32_t rd, bool is_y, uint32_t q) {
    emit_u16(ctx, avr_fmt_ldd_std(0x8000u, rd, is_y, q));
}
static inline void enc_std(AvrEncCtx *ctx, bool is_y, uint32_t q, uint32_t rr) {
    emit_u16(ctx, avr_fmt_ldd_std(0x8200u, rr, is_y, q));
}

/* Status, bit skip & control */
static inline void enc_sec(AvrEncCtx *ctx)   { emit_u16(ctx, 0x9408u); }
static inline void enc_cli(AvrEncCtx *ctx)   { emit_u16(ctx, 0x94F8u); }
static inline void enc_ijmp(AvrEncCtx *ctx)  { emit_u16(ctx, 0x9409u); }
static inline void enc_icall(AvrEncCtx *ctx) { emit_u16(ctx, 0x9509u); }
static inline void enc_ret(AvrEncCtx *ctx)   { emit_u16(ctx, 0x9508u); }

static inline void enc_sbrs(AvrEncCtx *ctx, uint32_t rr, uint32_t bit) {
    emit_u16(ctx, (uint16_t)(0xFE00u | ((rr & 0x1Fu) << 4u) | (bit & 7u)));
}

static inline void enc_br_imm(AvrEncCtx *ctx, AvrBrCond cond, int32_t word_off) {
    uint32_t base = (uint32_t)avr_br_base(cond);
    emit_u16(ctx, (uint16_t)(base | (((uint32_t)word_off & 0x7Fu) << 3u)));
}

static inline void enc_rjmp_imm(AvrEncCtx *ctx, int32_t word_off) {
    emit_u16(ctx, (uint16_t)(0xC000u | ((uint32_t)word_off & 0x0FFFu)));
}

static void enc_jmp_block(AvrEncCtx *ctx, uint32_t dst_b) {
    uint64_t pos = cur_pos(ctx);
    if (ctx->use_rjmp) {
        emit_u16(ctx, 0xC000u);
        add_fixup(ctx, pos, dst_b, 0u, AVR_FIX_RJMP12);
    } else {
        emit_u16(ctx, 0x940Cu);
        emit_u16(ctx, 0x0000u);
        add_fixup(ctx, pos, dst_b, 0u, AVR_FIX_JMP22);
    }
}

static void enc_call_sym(AvrEncCtx *ctx, const char *name) {
    uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, name, false);
    uint64_t pos = cur_pos(ctx);
    emit_u16(ctx, 0x940Eu);
    emit_u16(ctx, 0x0000u);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, R_AVR_CALL, 0);
}

/* =========================================================================
 * Mid-level Lowering Helpers (Parity with avr_asm.c)
 * ========================================================================= */

static bool avr_can_short_br(const AvrEncCtx *ctx, uint32_t tgt_blk) {
    if (!ctx->blk_word_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_word_off[tgt_blk] - ctx->blk_word_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_word_off[ctx->cur_blk + 1u] - ctx->blk_word_off[tgt_blk];
    }
    return dist <= 60u;
}

static void avr_emit_cond_br(AvrEncCtx *ctx, AvrBrCond bt, AvrBrCond bf, uint32_t dst_b) {
    if (avr_can_short_br(ctx, dst_b)) {
        uint64_t pos = cur_pos(ctx);
        uint16_t base = avr_br_base(bt);
        emit_u16(ctx, base);
        add_fixup(ctx, pos, dst_b, base, AVR_FIX_BR7);
    } else {
        enc_br_imm(ctx, bf, ctx->use_rjmp ? 1 : 2);
        enc_jmp_block(ctx, dst_b);
    }
}

static MPReg pick_high_tmp(MPReg avoid1, MPReg avoid2, MPReg avoid3) {
    if (AVR_Z != avoid1 && AVR_Z != avoid2 && AVR_Z != avoid3) return AVR_Z;
    if (AVR_X != avoid1 && AVR_X != avoid2 && AVR_X != avoid3) return AVR_X;
    return MREG_NONE;
}

static void emit_li_pair(AvrEncCtx *ctx, MPReg dst, uint16_t val) {
    uint32_t lo = avr_lo_reg(dst), hi = avr_hi_reg(dst);
    uint8_t blo = (uint8_t)(val & 0xFFu);
    uint8_t bhi = (uint8_t)((val >> 8u) & 0xFFu);
    if (dst >= AVR_PAIR(8)) {
        if (blo == 0u) enc_mov(ctx, lo, 1u);
        else           enc_ldi(ctx, lo, blo);
        if (bhi == 0u) enc_mov(ctx, hi, 1u);
        else           enc_ldi(ctx, hi, bhi);
    } else {
        if (blo == 0u) {
            enc_mov(ctx, lo, 1u);
        } else {
            enc_ldi(ctx, 30u, blo);
            enc_mov(ctx, lo, 30u);
        }
        if (bhi == 0u) {
            enc_mov(ctx, hi, 1u);
        } else if (bhi == blo) {
            enc_mov(ctx, hi, 30u);
        } else {
            enc_ldi(ctx, 30u, bhi);
            enc_mov(ctx, hi, 30u);
        }
    }
}

/* Add signed 16-bit immediate to a high pair (r16..r31) in place using adiw/sbiw or subi/sbci. */
static void emit_add_imm_high_inplace(AvrEncCtx *ctx, MPReg p, uint16_t imm, uint8_t w) {
    uint32_t lo = avr_lo_reg(p), hi = avr_hi_reg(p);
    if (w == 1u) {
        uint8_t neg8 = (uint8_t)(0u - (imm & 0xFFu));
        if (neg8 != 0u) {
            enc_subi(ctx, lo, neg8);
        }
        return;
    }
    if (imm == 0u) return;
    if (p >= AVR_PAIR(12) && p <= AVR_PAIR(15)) {
        int16_t simm = (int16_t)imm;
        if (simm >= 1 && simm <= 63) {
            enc_adiw(ctx, lo, (uint32_t)simm);
            return;
        }
        if (simm >= -63 && simm <= -1) {
            enc_sbiw(ctx, lo, (uint32_t)(-(int)simm));
            return;
        }
    }
    uint16_t neg = (uint16_t)(0u - imm);
    uint8_t nlo = (uint8_t)(neg & 0xFFu);
    uint8_t nhi = (uint8_t)((neg >> 8u) & 0xFFu);
    if (nlo == 0u) {
        enc_subi(ctx, hi, nhi);
        return;
    }
    enc_subi(ctx, lo, nlo);
    enc_sbci(ctx, hi, nhi);
}

static void emit_out_sp(AvrEncCtx *ctx, MPReg src) {
    uint32_t lo = avr_lo_reg(src), hi = avr_hi_reg(src);
    enc_in(ctx, 0u, AVR_IO_SREG);
    enc_cli(ctx);
    enc_out(ctx, AVR_IO_SPH, hi);
    enc_out(ctx, AVR_IO_SREG, 0u);
    enc_out(ctx, AVR_IO_SPL, lo);
}

typedef struct {
    AvrBrCond bt;
    AvrBrCond bf;
    bool      swap;
} AvrCondInfo;

static AvrCondInfo avr_cond_info(MCond cc) {
    static const AvrCondInfo TBL[16] = {
        [MCOND_EQ] = { AVR_BR_EQ, AVR_BR_NE, false },
        [MCOND_NE] = { AVR_BR_NE, AVR_BR_EQ, false },
        [MCOND_CC] = { AVR_BR_LO, AVR_BR_SH, false },
        [MCOND_CS] = { AVR_BR_SH, AVR_BR_LO, false },
        [MCOND_LT] = { AVR_BR_LT, AVR_BR_GE, false },
        [MCOND_GE] = { AVR_BR_GE, AVR_BR_LT, false },
        [MCOND_GT] = { AVR_BR_LT, AVR_BR_GE, true  },
        [MCOND_LE] = { AVR_BR_GE, AVR_BR_LT, true  },
        [MCOND_HI] = { AVR_BR_LO, AVR_BR_SH, true  },
        [MCOND_LS] = { AVR_BR_SH, AVR_BR_LO, true  }
    };
    unsigned idx = (unsigned)cc;
    if (idx < 16u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_CC || cc == MCOND_CS ||
                      cc == MCOND_LT || cc == MCOND_GE || cc == MCOND_GT || cc == MCOND_LE ||
                      cc == MCOND_HI || cc == MCOND_LS)) {
        return TBL[idx];
    }
    AvrCondInfo fb = { AVR_BR_EQ, AVR_BR_NE, false };
    return fb;
}

static void emit_cmp_and_cond(AvrEncCtx *ctx, MPReg lhs, MPReg rhs, uint8_t w, MCond cc,
                              AvrBrCond *out_bt, AvrBrCond *out_bf) {
    AvrCondInfo ci = avr_cond_info(cc);
    MPReg a = ci.swap ? rhs : lhs;
    MPReg b = ci.swap ? lhs : rhs;
    enc_cp(ctx, avr_lo_reg(a), avr_lo_reg(b));
    if (w == 2u) {
        enc_cpc(ctx, avr_hi_reg(a), avr_hi_reg(b));
    }
    *out_bt = ci.bt;
    *out_bf = ci.bf;
}

static void emit_cmp_imm_and_cond(AvrEncCtx *ctx, MPReg lhs, MPReg avoid_dst, uint16_t imm,
                                  uint8_t w, MCond cc,
                                  AvrBrCond *out_bt, AvrBrCond *out_bf) {
    if (w == 1u) imm &= 0xFFu;
    if (imm != 0u) {
        if (cc == MCOND_HI) {
            if ((w == 1u && imm < 0xFFu) || (w == 2u && imm < 0xFFFFu)) {
                imm = (uint16_t)(imm + 1u);
                cc = MCOND_CS;
            }
        } else if (cc == MCOND_LS) {
            if ((w == 1u && imm < 0xFFu) || (w == 2u && imm < 0xFFFFu)) {
                imm = (uint16_t)(imm + 1u);
                cc = MCOND_CC;
            }
        } else if (cc == MCOND_GT || cc == MCOND_LE) {
            int16_t simm = (w == 1u) ? (int16_t)(int8_t)imm : (int16_t)imm;
            int16_t smax = (w == 1u) ? 127 : 32767;
            if (simm < smax) {
                imm = (uint16_t)(imm + 1u);
                if (w == 1u) imm &= 0xFFu;
                cc = (cc == MCOND_GT) ? MCOND_GE : MCOND_LT;
            }
        }
    }

    AvrCondInfo ci = avr_cond_info(cc);
    *out_bt = ci.bt;
    *out_bf = ci.bf;

    if (imm == 0u) {
        if (!ci.swap) {
            if (w == 1u) {
                if (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE) {
                    enc_tst(ctx, avr_lo_reg(lhs));
                } else {
                    enc_cp(ctx, avr_lo_reg(lhs), 1u);
                }
            } else if (cc == MCOND_LT || cc == MCOND_GE) {
                enc_tst(ctx, avr_hi_reg(lhs));
            } else {
                enc_cp(ctx, avr_lo_reg(lhs), 1u);
                enc_cpc(ctx, avr_hi_reg(lhs), 1u);
            }
        } else {
            enc_cp(ctx, 1u, avr_lo_reg(lhs));
            if (w == 2u) {
                enc_cpc(ctx, 1u, avr_hi_reg(lhs));
            }
        }
        return;
    }

    uint8_t blo = (uint8_t)(imm & 0xFFu);
    uint8_t bhi = (uint8_t)((imm >> 8u) & 0xFFu);
    if (!ci.swap && lhs >= AVR_PAIR(8)) {
        enc_cpi(ctx, avr_lo_reg(lhs), blo);
        if (w == 2u) {
            if (bhi == 0u) {
                enc_cpc(ctx, avr_hi_reg(lhs), 1u);
            } else {
                uint32_t tr;
                bool need_push = false;
                if (avoid_dst != MREG_NONE && avoid_dst >= AVR_PAIR(8) && avoid_dst != lhs) {
                    tr = avr_lo_reg(avoid_dst);
                } else {
                    MPReg t = (lhs == AVR_Z) ? AVR_X : AVR_Z;
                    tr = avr_lo_reg(t);
                    need_push = true;
                }
                if (need_push) enc_push(ctx, tr);
                enc_ldi(ctx, tr, bhi);
                enc_cpc(ctx, avr_hi_reg(lhs), tr);
                if (need_push) enc_pop(ctx, tr);
            }
        }
        return;
    }

    uint32_t tr;
    bool need_push = false;
    if (avoid_dst != MREG_NONE && avoid_dst >= AVR_PAIR(8) && avoid_dst != lhs) {
        tr = avr_lo_reg(avoid_dst);
    } else {
        MPReg t = (lhs == AVR_Z) ? AVR_X : AVR_Z;
        tr = avr_lo_reg(t);
        need_push = true;
    }
    if (need_push) enc_push(ctx, tr);
    if (!ci.swap) {
        if (blo == 0u) {
            enc_cp(ctx, avr_lo_reg(lhs), 1u);
        } else {
            enc_ldi(ctx, tr, blo);
            enc_cp(ctx, avr_lo_reg(lhs), tr);
        }
        if (w == 2u) {
            if (bhi == 0u) {
                enc_cpc(ctx, avr_hi_reg(lhs), 1u);
            } else {
                enc_ldi(ctx, tr, bhi);
                enc_cpc(ctx, avr_hi_reg(lhs), tr);
            }
        }
    } else {
        if (blo == 0u) {
            enc_cp(ctx, 1u, avr_lo_reg(lhs));
        } else {
            enc_ldi(ctx, tr, blo);
            enc_cp(ctx, tr, avr_lo_reg(lhs));
        }
        if (w == 2u) {
            if (bhi == 0u) {
                enc_cpc(ctx, 1u, avr_hi_reg(lhs));
            } else {
                enc_ldi(ctx, tr, bhi);
                enc_cpc(ctx, tr, avr_hi_reg(lhs));
            }
        }
    }
    if (need_push) enc_pop(ctx, tr);
}

static void emit_ldd_base(AvrEncCtx *ctx, MPReg d, MPReg base_reg, bool is_y, uint32_t disp,
                          uint8_t w, bool is_signed) {
    if (w == 1u) {
        enc_ldd(ctx, avr_lo_reg(d), is_y, disp);
        if (is_signed) {
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            enc_mov(ctx, hi, lo);
            enc_lsl(ctx, hi);
            enc_sbc(ctx, hi, hi);
        }
        return;
    }
    if (d == base_reg) {
        enc_ldd(ctx, 0u, is_y, disp);
        enc_ldd(ctx, avr_hi_reg(d), is_y, disp + 1u);
        enc_mov(ctx, avr_lo_reg(d), 0u);
    } else {
        enc_ldd(ctx, avr_lo_reg(d), is_y, disp);
        enc_ldd(ctx, avr_hi_reg(d), is_y, disp + 1u);
    }
}

/* =========================================================================
 * MIR Instruction Encoder
 * ========================================================================= */

static bool encode_inst(AvrEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_AVR_LI:
            emit_li_pair(ctx, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm);
            return true;

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
            return true;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg t = (d >= AVR_PAIR(8)) ? d : AVR_Z;
            bool is_func = ins->ops[1].u.sym.is_func;
            int64_t addend = is_func ? 0 : ins->ops[1].u.sym.offset;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            uint32_t r_lo = is_func ? R_AVR_LO8_LDI_PM : R_AVR_LO8_LDI;
            uint32_t r_hi = is_func ? R_AVR_HI8_LDI_PM : R_AVR_HI8_LDI;

            uint64_t lo_pos = cur_pos(ctx);
            enc_ldi(ctx, avr_lo_reg(t), 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lo_pos, sym_idx, r_lo, addend);

            uint64_t hi_pos = cur_pos(ctx);
            enc_ldi(ctx, avr_hi_reg(t), 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, hi_pos, sym_idx, r_hi, addend);

            if (t != d) {
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(t));
            }
            return true;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            bool is_progmem = (ins->aux_id != 0u);
            if (!is_progmem && disp == 0 && base == AVR_X && w == 1u) {
                enc_ld_x(ctx, avr_lo_reg(d));
                if (ins->is_signed) {
                    uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
                    enc_mov(ctx, hi, lo);
                    enc_lsl(ctx, hi);
                    enc_sbc(ctx, hi, hi);
                }
                return true;
            }
            if (!is_progmem && disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                if (base == AVR_Y || base == AVR_Z) {
                    emit_ldd_base(ctx, d, base, (base == AVR_Y), (uint32_t)disp, w, ins->is_signed);
                    return true;
                }
                enc_movw(ctx, 30u, avr_lo_reg(base));
                emit_ldd_base(ctx, d, AVR_Z, false, (uint32_t)disp, w, ins->is_signed);
                return true;
            }
            if (base != AVR_Z) {
                enc_movw(ctx, 30u, avr_lo_reg(base));
            }
            if (disp != 0) {
                emit_add_imm_high_inplace(ctx, AVR_Z, (uint16_t)disp, 2u);
            }
            if (w == 1u) {
                if (is_progmem) enc_lpm_z(ctx, avr_lo_reg(d));
                else            enc_ldd(ctx, avr_lo_reg(d), false, 0u);
                if (ins->is_signed) {
                    uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
                    enc_mov(ctx, hi, lo);
                    enc_lsl(ctx, hi);
                    enc_sbc(ctx, hi, hi);
                }
            } else if (d == AVR_Z) {
                if (is_progmem) {
                    enc_lpm_z_inc(ctx, 0u);
                    enc_lpm_z(ctx, 31u);
                } else {
                    enc_ld_z_inc(ctx, 0u);
                    enc_ldd(ctx, 31u, false, 0u);
                }
                enc_mov(ctx, 30u, 0u);
            } else {
                if (is_progmem) {
                    enc_lpm_z_inc(ctx, avr_lo_reg(d));
                    enc_lpm_z(ctx, avr_hi_reg(d));
                } else {
                    enc_ld_z_inc(ctx, avr_lo_reg(d));
                    enc_ldd(ctx, avr_hi_reg(d), false, 0u);
                }
            }
            return true;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            if (disp == 0 && base == AVR_X && w == 1u) {
                enc_st_x(ctx, avr_lo_reg(s));
                return true;
            }
            if (disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                uint32_t udisp = (uint32_t)disp;
                if (base == AVR_Y || base == AVR_Z) {
                    bool is_y = (base == AVR_Y);
                    enc_std(ctx, is_y, udisp, avr_lo_reg(s));
                    if (w == 2u) {
                        enc_std(ctx, is_y, udisp + 1u, avr_hi_reg(s));
                    }
                    return true;
                }
                if (s != AVR_Z) {
                    enc_movw(ctx, 30u, avr_lo_reg(base));
                    enc_std(ctx, false, udisp, avr_lo_reg(s));
                    if (w == 2u) {
                        enc_std(ctx, false, udisp + 1u, avr_hi_reg(s));
                    }
                } else {
                    enc_push(ctx, 31u);
                    enc_push(ctx, 30u);
                    if (w == 2u) enc_push(ctx, 31u);
                    enc_push(ctx, 30u);
                    enc_movw(ctx, 30u, avr_lo_reg(base));
                    enc_pop(ctx, 0u);
                    enc_std(ctx, false, udisp, 0u);
                    if (w == 2u) {
                        enc_pop(ctx, 0u);
                        enc_std(ctx, false, udisp + 1u, 0u);
                    }
                    enc_pop(ctx, 30u);
                    enc_pop(ctx, 31u);
                }
                return true;
            }
            if (s != AVR_Z) {
                if (base != AVR_Z) enc_movw(ctx, 30u, avr_lo_reg(base));
                if (disp != 0) emit_add_imm_high_inplace(ctx, AVR_Z, (uint16_t)disp, 2u);
                if (w == 1u) {
                    enc_std(ctx, false, 0u, avr_lo_reg(s));
                } else {
                    enc_st_z_inc(ctx, avr_lo_reg(s));
                    enc_std(ctx, false, 0u, avr_hi_reg(s));
                }
            } else {
                enc_push(ctx, 31u);
                enc_push(ctx, 30u);
                if (w == 2u) enc_push(ctx, 31u);
                enc_push(ctx, 30u);
                if (base != AVR_Z) enc_movw(ctx, 30u, avr_lo_reg(base));
                if (disp != 0) emit_add_imm_high_inplace(ctx, AVR_Z, (uint16_t)disp, 2u);
                enc_pop(ctx, 0u);
                if (w == 1u) {
                    enc_std(ctx, false, 0u, 0u);
                } else {
                    enc_st_z_inc(ctx, 0u);
                    enc_pop(ctx, 0u);
                    enc_std(ctx, false, 0u, 0u);
                }
                enc_pop(ctx, 30u);
                enc_pop(ctx, 31u);
            }
            return true;
        }

        case MI_AVR_PUSH: {
            MPReg p = ins->ops[0].u.preg;
            enc_push(ctx, avr_lo_reg(p));
            enc_push(ctx, avr_hi_reg(p));
            return true;
        }

        case MI_AVR_POP: {
            MPReg p = ins->ops[0].u.preg;
            enc_pop(ctx, avr_hi_reg(p));
            enc_pop(ctx, avr_lo_reg(p));
            return true;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            enc_in(ctx, avr_lo_reg(d), AVR_IO_SPL);
            enc_in(ctx, avr_hi_reg(d), AVR_IO_SPH);
            return true;
        }

        case MI_AVR_OUT_SP:
            emit_out_sp(ctx, ins->ops[0].u.preg);
            return true;

        case MI_AVR_ADJ_SP: {
            int16_t sdelta = (int16_t)ins->ops[0].u.imm;
            if (sdelta == 0) return true;
            if (sdelta < 0 && sdelta >= -6) {
                for (int k = 0; k < -(int)sdelta; ++k) enc_push(ctx, 1u);
                return true;
            }
            if (sdelta > 0 && sdelta <= 6) {
                for (int k = 0; k < (int)sdelta; ++k) enc_pop(ctx, 0u);
                return true;
            }
            enc_in(ctx, 30u, AVR_IO_SPL);
            enc_in(ctx, 31u, AVR_IO_SPH);
            emit_add_imm_high_inplace(ctx, AVR_Z, (uint16_t)sdelta, 2u);
            emit_out_sp(ctx, AVR_Z);
            return true;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg rhs = b;
            if (d == a) {
                rhs = b;
            } else if (d == b) {
                rhs = a;
            } else {
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(a));
                rhs = b;
            }
            enc_add(ctx, avr_lo_reg(d), avr_lo_reg(rhs));
            if (ins->width == 2u) {
                enc_adc(ctx, avr_hi_reg(d), avr_hi_reg(rhs));
            }
            return true;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            if ((ins->width == 1u && (imm & 0xFFu) == 0u) || (ins->width == 2u && imm == 0u)) {
                if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                return true;
            }
            if (ins->width == 1u && ((imm & 0xFFu) == 1u || (imm & 0xFFu) == 0xFFu)) {
                if (d != s) enc_mov(ctx, avr_lo_reg(d), avr_lo_reg(s));
                if ((imm & 0xFFu) == 1u) enc_inc(ctx, avr_lo_reg(d));
                else                     enc_dec(ctx, avr_lo_reg(d));
                return true;
            }
            if (d >= AVR_PAIR(8)) {
                if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                emit_add_imm_high_inplace(ctx, d, imm, ins->width);
            } else if (ins->width == 2u && d == s && (imm == 1u || imm == 0xFFFFu)) {
                enc_sec(ctx);
                if (imm == 1u) {
                    enc_adc(ctx, avr_lo_reg(d), 1u);
                    enc_adc(ctx, avr_hi_reg(d), 1u);
                } else {
                    enc_sbc(ctx, avr_lo_reg(d), 1u);
                    enc_sbc(ctx, avr_hi_reg(d), 1u);
                }
            } else {
                MPReg t = pick_high_tmp(d, s, MREG_NONE);
                enc_movw(ctx, avr_lo_reg(t), avr_lo_reg(s));
                emit_add_imm_high_inplace(ctx, t, imm, ins->width);
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(t));
            }
            return true;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (a == b) {
                enc_mov(ctx, avr_lo_reg(d), 1u);
                if (ins->width == 2u) enc_mov(ctx, avr_hi_reg(d), 1u);
                return true;
            }
            if (d == a) {
                enc_sub(ctx, avr_lo_reg(d), avr_lo_reg(b));
                if (ins->width == 2u) enc_sbc(ctx, avr_hi_reg(d), avr_hi_reg(b));
            } else if (d != b) {
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(a));
                enc_sub(ctx, avr_lo_reg(d), avr_lo_reg(b));
                if (ins->width == 2u) enc_sbc(ctx, avr_hi_reg(d), avr_hi_reg(b));
            } else {
                if (ins->width == 1u) {
                    enc_mov(ctx, 0u, avr_lo_reg(d));
                    enc_mov(ctx, avr_lo_reg(d), avr_lo_reg(a));
                    enc_sub(ctx, avr_lo_reg(d), 0u);
                } else {
                    enc_push(ctx, avr_hi_reg(d));
                    enc_mov(ctx, 0u, avr_lo_reg(d));
                    enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(a));
                    enc_sub(ctx, avr_lo_reg(d), 0u);
                    enc_pop(ctx, 0u);
                    enc_sbc(ctx, avr_hi_reg(d), 0u);
                }
            }
            return true;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                enc_mul(ctx, avr_lo_reg(a), avr_lo_reg(b));
                enc_mov(ctx, avr_lo_reg(d), 0u);
                enc_clr(ctx, 1u);
            } else {
                enc_mul(ctx, avr_lo_reg(a), avr_lo_reg(b));
                enc_movw(ctx, avr_lo_reg(d), 0u);
                enc_mul(ctx, avr_hi_reg(a), avr_lo_reg(b));
                enc_add(ctx, avr_hi_reg(d), 0u);
                enc_mul(ctx, avr_lo_reg(a), avr_hi_reg(b));
                enc_add(ctx, avr_hi_reg(d), 0u);
                enc_clr(ctx, 1u);
            }
            return true;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dl = ins->ops[0].u.preg, dh = ins->ops[1].u.preg;
            MPReg a  = ins->ops[2].u.preg, b  = ins->ops[3].u.preg;
            enc_mul(ctx, avr_lo_reg(a), avr_lo_reg(b));
            enc_movw(ctx, avr_lo_reg(dl), 0u);
            enc_mul(ctx, avr_hi_reg(a), avr_hi_reg(b));
            enc_movw(ctx, avr_lo_reg(dh), 0u);
            enc_mul(ctx, avr_lo_reg(a), avr_hi_reg(b));
            enc_add(ctx, avr_hi_reg(dl), 0u);
            enc_adc(ctx, avr_lo_reg(dh), 1u);
            enc_clr(ctx, 1u);
            enc_adc(ctx, avr_hi_reg(dh), 1u);
            enc_mul(ctx, avr_hi_reg(a), avr_lo_reg(b));
            enc_add(ctx, avr_hi_reg(dl), 0u);
            enc_adc(ctx, avr_lo_reg(dh), 1u);
            enc_clr(ctx, 1u);
            enc_adc(ctx, avr_hi_reg(dh), 1u);
            if (ins->is_signed) {
                enc_sbrs(ctx, avr_hi_reg(a), 7u);
                enc_rjmp_imm(ctx, 2);
                enc_sub(ctx, avr_lo_reg(dh), avr_lo_reg(b));
                enc_sbc(ctx, avr_hi_reg(dh), avr_hi_reg(b));

                enc_sbrs(ctx, avr_hi_reg(b), 7u);
                enc_rjmp_imm(ctx, 2);
                enc_sub(ctx, avr_lo_reg(dh), avr_lo_reg(a));
                enc_sbc(ctx, avr_hi_reg(dh), avr_hi_reg(a));
            }
            return true;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg rhs = b;
            if (d == a) rhs = b;
            else if (d == b) rhs = a;
            else { enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(a)); rhs = b; }
            uint16_t base = (ins->op == MI_AVR_AND) ? 0x2000u
                          : (ins->op == MI_AVR_OR)  ? 0x2800u : 0x2400u;
            emit_u16(ctx, avr_fmt_rr(base, avr_lo_reg(d), avr_lo_reg(rhs)));
            if (ins->width == 2u) {
                emit_u16(ctx, avr_fmt_rr(base, avr_hi_reg(d), avr_hi_reg(rhs)));
            }
            return true;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            uint8_t blo = (uint8_t)(imm & 0xFFu), bhi = (uint8_t)((imm >> 8u) & 0xFFu);
            if (ins->op == MI_AVR_XORI) {
                if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                if (blo == 0xFFu) enc_com(ctx, avr_lo_reg(d));
                if (ins->width == 2u && bhi == 0xFFu) enc_com(ctx, avr_hi_reg(d));
                bool need_lo = (blo != 0u && blo != 0xFFu);
                bool need_hi = (ins->width == 2u && bhi != 0u && bhi != 0xFFu);
                if (need_lo || need_hi) {
                    MPReg t = pick_high_tmp(d, s, MREG_NONE);
                    bool push_t = (t == MREG_NONE);
                    if (push_t) {
                        t = (d == AVR_Z) ? AVR_X : AVR_Z;
                        enc_push(ctx, avr_lo_reg(t));
                    }
                    if (need_lo) {
                        enc_ldi(ctx, avr_lo_reg(t), blo);
                        enc_eor(ctx, avr_lo_reg(d), avr_lo_reg(t));
                    }
                    if (need_hi) {
                        enc_ldi(ctx, avr_lo_reg(t), bhi);
                        enc_eor(ctx, avr_hi_reg(d), avr_lo_reg(t));
                    }
                    if (push_t) enc_pop(ctx, avr_lo_reg(t));
                }
                return true;
            }
            if (ins->op == MI_AVR_ANDI) {
                if ((ins->width == 1u && blo == 0u) || (ins->width == 2u && imm == 0u)) {
                    enc_mov(ctx, avr_lo_reg(d), 1u);
                    if (ins->width == 2u) enc_mov(ctx, avr_hi_reg(d), 1u);
                    return true;
                }
                if ((ins->width == 1u && blo == 0xFFu) || (ins->width == 2u && imm == 0xFFFFu)) {
                    if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                    return true;
                }
                if (ins->width == 2u && blo == 0xFFu && bhi == 0u) {
                    if (d != s) enc_mov(ctx, avr_lo_reg(d), avr_lo_reg(s));
                    enc_mov(ctx, avr_hi_reg(d), 1u);
                    return true;
                }
                if (ins->width == 2u && blo == 0u && bhi == 0xFFu) {
                    if (d != s) enc_mov(ctx, avr_hi_reg(d), avr_hi_reg(s));
                    enc_mov(ctx, avr_lo_reg(d), 1u);
                    return true;
                }
                if (d >= AVR_PAIR(8)) {
                    if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                    if (blo == 0u)         enc_mov(ctx, avr_lo_reg(d), 1u);
                    else if (blo != 0xFFu) enc_andi(ctx, avr_lo_reg(d), blo);
                    if (ins->width == 2u) {
                        if (bhi == 0u)         enc_mov(ctx, avr_hi_reg(d), 1u);
                        else if (bhi != 0xFFu) enc_andi(ctx, avr_hi_reg(d), bhi);
                    }
                } else {
                    MPReg t = pick_high_tmp(d, s, MREG_NONE);
                    enc_movw(ctx, avr_lo_reg(t), avr_lo_reg(s));
                    if (blo == 0u)         enc_mov(ctx, avr_lo_reg(t), 1u);
                    else if (blo != 0xFFu) enc_andi(ctx, avr_lo_reg(t), blo);
                    if (ins->width == 2u) {
                        if (bhi == 0u)         enc_mov(ctx, avr_hi_reg(t), 1u);
                        else if (bhi != 0xFFu) enc_andi(ctx, avr_hi_reg(t), bhi);
                    }
                    enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(t));
                }
                return true;
            }
            /* MI_AVR_ORI */
            if ((ins->width == 1u && blo == 0u) || (ins->width == 2u && imm == 0u)) {
                if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                return true;
            }
            if (d >= AVR_PAIR(8)) {
                if (d != s) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(s));
                if (blo != 0u) enc_ori(ctx, avr_lo_reg(d), blo);
                if (ins->width == 2u && bhi != 0u) enc_ori(ctx, avr_hi_reg(d), bhi);
            } else {
                MPReg t = pick_high_tmp(d, s, MREG_NONE);
                enc_movw(ctx, avr_lo_reg(t), avr_lo_reg(s));
                if (blo != 0u) enc_ori(ctx, avr_lo_reg(t), blo);
                if (ins->width == 2u && bhi != 0u) enc_ori(ctx, avr_hi_reg(t), bhi);
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(t));
            }
            return true;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t amt = (uint32_t)ins->ops[2].u.imm;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            if (ins->width == 2u && amt == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    if (d == s) {
                        enc_lsl(ctx, hi);
                        enc_sbc(ctx, hi, hi);
                        enc_mov(ctx, lo, hi);
                    } else {
                        enc_mov(ctx, lo, avr_hi_reg(s));
                        enc_lsl(ctx, lo);
                        enc_sbc(ctx, lo, lo);
                        enc_mov(ctx, hi, lo);
                    }
                    return true;
                }
                if (ins->op == MI_AVR_SHRI) {
                    if (d == s) {
                        enc_lsl(ctx, hi);
                        enc_mov(ctx, lo, 1u);
                        enc_rol(ctx, lo);
                        enc_mov(ctx, hi, 1u);
                    } else {
                        enc_mov(ctx, lo, avr_hi_reg(s));
                        enc_lsl(ctx, lo);
                        enc_mov(ctx, lo, 1u);
                        enc_rol(ctx, lo);
                        enc_mov(ctx, hi, 1u);
                    }
                    return true;
                }
                if (ins->op == MI_AVR_SHLI) {
                    if (d == s) {
                        enc_ror(ctx, lo);
                        enc_mov(ctx, hi, 1u);
                        enc_ror(ctx, hi);
                        enc_mov(ctx, lo, 1u);
                    } else {
                        enc_mov(ctx, hi, avr_lo_reg(s));
                        enc_ror(ctx, hi);
                        enc_mov(ctx, hi, 1u);
                        enc_ror(ctx, hi);
                        enc_mov(ctx, lo, 1u);
                    }
                    return true;
                }
            }
            if (ins->width == 1u) {
                if (d != s) enc_mov(ctx, lo, avr_lo_reg(s));
                if (amt == 7u) {
                    if (ins->op == MI_AVR_SARI) {
                        enc_lsl(ctx, lo);
                        enc_sbc(ctx, lo, lo);
                        return true;
                    }
                    if (ins->op == MI_AVR_SHRI) {
                        enc_lsl(ctx, lo);
                        enc_mov(ctx, lo, 1u);
                        enc_rol(ctx, lo);
                        return true;
                    }
                    if (ins->op == MI_AVR_SHLI) {
                        enc_ror(ctx, lo);
                        enc_mov(ctx, lo, 1u);
                        enc_ror(ctx, lo);
                        return true;
                    }
                }
                if (amt == 4u && d >= AVR_PAIR(8) && ins->op != MI_AVR_SARI) {
                    enc_swap(ctx, lo);
                    enc_andi(ctx, lo, (ins->op == MI_AVR_SHRI) ? 15u : 240u);
                    return true;
                }
                for (uint32_t k = 0u; k < amt; ++k) {
                    if (ins->op == MI_AVR_SHLI)      enc_lsl(ctx, lo);
                    else if (ins->op == MI_AVR_SHRI) enc_lsr(ctx, lo);
                    else                             enc_asr(ctx, lo);
                }
            } else {
                if (d != s) enc_movw(ctx, lo, avr_lo_reg(s));
                if (amt >= 8u) {
                    if (ins->op == MI_AVR_SHLI) {
                        enc_mov(ctx, hi, lo);
                        enc_mov(ctx, lo, 1u);
                        for (uint32_t k = 8u; k < amt; ++k) enc_lsl(ctx, hi);
                    } else if (ins->op == MI_AVR_SHRI) {
                        enc_mov(ctx, lo, hi);
                        enc_mov(ctx, hi, 1u);
                        for (uint32_t k = 8u; k < amt; ++k) enc_lsr(ctx, lo);
                    } else {
                        enc_mov(ctx, lo, hi);
                        enc_lsl(ctx, hi);
                        enc_sbc(ctx, hi, hi);
                        for (uint32_t k = 8u; k < amt; ++k) enc_asr(ctx, lo);
                    }
                } else {
                    for (uint32_t k = 0u; k < amt; ++k) {
                        if (ins->op == MI_AVR_SHLI) {
                            enc_lsl(ctx, lo);
                            enc_rol(ctx, hi);
                        } else if (ins->op == MI_AVR_SHRI) {
                            enc_lsr(ctx, hi);
                            enc_ror(ctx, lo);
                        } else {
                            enc_asr(ctx, hi);
                            enc_ror(ctx, lo);
                        }
                    }
                }
            }
            return true;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            int32_t body_words = (ins->width == 1u) ? 1 : 2;
            enc_mov(ctx, 0u, avr_lo_reg(cnt));
            if (d != a) enc_movw(ctx, lo, avr_lo_reg(a));
            enc_tst(ctx, 0u);
            enc_br_imm(ctx, AVR_BR_EQ, body_words + 2);
            if (ins->width == 1u) {
                if (ins->op == MI_AVR_SHL)      enc_lsl(ctx, lo);
                else if (ins->op == MI_AVR_SHR) enc_lsr(ctx, lo);
                else                            enc_asr(ctx, lo);
            } else if (ins->op == MI_AVR_SHL) {
                enc_lsl(ctx, lo);
                enc_rol(ctx, hi);
            } else if (ins->op == MI_AVR_SHR) {
                enc_lsr(ctx, hi);
                enc_ror(ctx, lo);
            } else {
                enc_asr(ctx, hi);
                enc_ror(ctx, lo);
            }
            enc_dec(ctx, 0u);
            enc_br_imm(ctx, AVR_BR_NE, -(body_words + 2));
            return true;
        }

        case MI_AVR_FSHR16I: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg, a = ins->ops[2].u.preg;
            uint32_t k = (uint32_t)ins->ops[3].u.imm & 15u;
            uint32_t dl = avr_lo_reg(d), dh = avr_hi_reg(d);
            uint32_t al = avr_lo_reg(a), ah = avr_hi_reg(a);
            uint32_t bl = avr_lo_reg(b), bh = avr_hi_reg(b);
            if (k == 8u) {
                if (d == a && d == b) {
                    enc_mov(ctx, 0u, dl);
                    enc_mov(ctx, dl, dh);
                    enc_mov(ctx, dh, 0u);
                } else if (d == b) {
                    enc_mov(ctx, dh, bl);
                    enc_mov(ctx, dl, ah);
                } else {
                    enc_mov(ctx, dl, ah);
                    enc_mov(ctx, dh, bl);
                }
            } else if (k >= 1u && k <= 4u) {
                enc_mov(ctx, 0u, bl);
                if (d != a) enc_movw(ctx, dl, al);
                for (uint32_t i = 0u; i < k; ++i) {
                    enc_lsr(ctx, 0u);
                    enc_ror(ctx, dh);
                    enc_ror(ctx, dl);
                }
            } else if (k >= 12u && k <= 15u) {
                uint32_t s = 16u - k;
                enc_mov(ctx, 0u, ah);
                if (d != b) enc_movw(ctx, dl, bl);
                for (uint32_t i = 0u; i < s; ++i) {
                    enc_lsl(ctx, 0u);
                    enc_rol(ctx, dl);
                    enc_rol(ctx, dh);
                }
            } else if (k >= 5u && k <= 7u) {
                uint32_t s = 8u - k;
                enc_mov(ctx, 0u, al);
                if (d == a && d == b) {
                    enc_mov(ctx, dl, dh);
                    enc_mov(ctx, dh, 0u);
                } else if (d == b) {
                    enc_mov(ctx, dh, bl);
                    enc_mov(ctx, dl, ah);
                } else {
                    enc_mov(ctx, dl, ah);
                    enc_mov(ctx, dh, bl);
                }
                for (uint32_t i = 0u; i < s; ++i) {
                    enc_lsl(ctx, 0u);
                    enc_rol(ctx, dl);
                    enc_rol(ctx, dh);
                }
            } else {
                uint32_t r = k - 8u;
                enc_mov(ctx, 0u, bh);
                if (d == a && d == b) {
                    enc_mov(ctx, dh, dl);
                    enc_mov(ctx, dl, 0u);
                } else if (d == b) {
                    enc_mov(ctx, dh, bl);
                    enc_mov(ctx, dl, ah);
                } else {
                    enc_mov(ctx, dl, ah);
                    enc_mov(ctx, dh, bl);
                }
                for (uint32_t i = 0u; i < r; ++i) {
                    enc_lsr(ctx, 0u);
                    enc_ror(ctx, dh);
                    enc_ror(ctx, dl);
                }
            }
            return true;
        }

        case MI_AVR_ADD_CY: {
            MPReg d = ins->ops[0].u.preg, h0 = ins->ops[1].u.preg;
            MPReg ca = ins->ops[2].u.preg, cb = ins->ops[3].u.preg;
            enc_cp(ctx, avr_lo_reg(ca), avr_lo_reg(cb));
            enc_cpc(ctx, avr_hi_reg(ca), avr_hi_reg(cb));
            if (d != h0) enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(h0));
            if (ins->is_signed) {
                enc_sbc(ctx, avr_lo_reg(d), 1u);
                enc_sbc(ctx, avr_hi_reg(d), 1u);
            } else {
                enc_adc(ctx, avr_lo_reg(d), 1u);
                enc_adc(ctx, avr_hi_reg(d), 1u);
            }
            return true;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) enc_mov(ctx, avr_lo_reg(d), avr_lo_reg(s));
            enc_mov(ctx, avr_hi_reg(d), 1u);
            return true;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            if (d != s) enc_mov(ctx, lo, avr_lo_reg(s));
            enc_mov(ctx, hi, lo);
            enc_lsl(ctx, hi);
            enc_sbc(ctx, hi, hi);
            return true;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (ins->width == 2u && ins->ops[2].kind == MOP_IMM &&
                (uint16_t)ins->ops[2].u.imm == 0u && ins->ops[3].u.cond == MCOND_LT) {
                uint32_t dlo = avr_lo_reg(d), dhi = avr_hi_reg(d);
                if (d == a) {
                    enc_lsl(ctx, dhi);
                    enc_mov(ctx, dlo, 1u);
                    enc_rol(ctx, dlo);
                    enc_mov(ctx, dhi, 1u);
                } else {
                    enc_mov(ctx, dlo, avr_hi_reg(a));
                    enc_lsl(ctx, dlo);
                    enc_mov(ctx, dlo, 1u);
                    enc_rol(ctx, dlo);
                    enc_mov(ctx, dhi, 1u);
                }
                return true;
            }
            AvrBrCond bt = AVR_BR_EQ, bf = AVR_BR_NE;
            if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm_and_cond(ctx, a, d, (uint16_t)ins->ops[2].u.imm,
                                      ins->width, ins->ops[3].u.cond, &bt, &bf);
            } else {
                emit_cmp_and_cond(ctx, a, ins->ops[2].u.preg,
                                  ins->width, ins->ops[3].u.cond, &bt, &bf);
            }
            if (bt == AVR_BR_LO) {
                enc_mov(ctx, avr_lo_reg(d), 1u);
                enc_rol(ctx, avr_lo_reg(d));
                enc_mov(ctx, avr_hi_reg(d), 1u);
                return true;
            }
            if (bt == AVR_BR_SH) {
                enc_sbc(ctx, avr_lo_reg(d), avr_lo_reg(d));
                enc_inc(ctx, avr_lo_reg(d));
                enc_mov(ctx, avr_hi_reg(d), 1u);
                return true;
            }
            enc_mov(ctx, avr_lo_reg(d), 1u);
            enc_mov(ctx, avr_hi_reg(d), 1u);
            enc_br_imm(ctx, bf, 1);
            enc_inc(ctx, avr_lo_reg(d));
            return true;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return true;
            if (d == fv) {
                enc_tst(ctx, avr_lo_reg(cond));
                enc_br_imm(ctx, AVR_BR_EQ, 1);
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(tv));
                return true;
            }
            if (d == tv) {
                enc_tst(ctx, avr_lo_reg(cond));
                enc_br_imm(ctx, AVR_BR_NE, 1);
                enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(fv));
                return true;
            }
            enc_tst(ctx, avr_lo_reg(cond));
            enc_br_imm(ctx, AVR_BR_NE, 2);
            enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(fv));
            enc_rjmp_imm(ctx, 1);
            enc_movw(ctx, avr_lo_reg(d), avr_lo_reg(tv));
            return true;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg;
            bool save_z = (ptr != AVR_Z && d != AVR_Z);
            enc_in(ctx, 0u, AVR_IO_SREG);
            enc_push(ctx, 0u);
            enc_cli(ctx);
            if (save_z) {
                enc_push(ctx, 31u);
                enc_push(ctx, 30u);
            }
            if (ptr != AVR_Z) enc_movw(ctx, 30u, avr_lo_reg(ptr));
            if (ins->width == 1u) {
                enc_ldd(ctx, avr_lo_reg(d), false, 0u);
            } else if (d == AVR_Z) {
                enc_ldd(ctx, 0u, false, 0u);
                enc_ldd(ctx, 31u, false, 1u);
                enc_mov(ctx, 30u, 0u);
            } else {
                enc_ldd(ctx, avr_lo_reg(d), false, 0u);
                enc_ldd(ctx, avr_hi_reg(d), false, 1u);
            }
            if (save_z) {
                enc_pop(ctx, 30u);
                enc_pop(ctx, 31u);
            }
            enc_pop(ctx, 0u);
            enc_out(ctx, AVR_IO_SREG, 0u);
            return true;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg val = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg;
            enc_in(ctx, 0u, AVR_IO_SREG);
            enc_push(ctx, 0u);
            enc_cli(ctx);
            if (ptr == AVR_Z) {
                enc_std(ctx, false, 0u, avr_lo_reg(val));
                if (ins->width == 2u) enc_std(ctx, false, 1u, avr_hi_reg(val));
            } else if (val != AVR_Z) {
                enc_push(ctx, 31u);
                enc_push(ctx, 30u);
                enc_movw(ctx, 30u, avr_lo_reg(ptr));
                enc_std(ctx, false, 0u, avr_lo_reg(val));
                if (ins->width == 2u) enc_std(ctx, false, 1u, avr_hi_reg(val));
                enc_pop(ctx, 30u);
                enc_pop(ctx, 31u);
            } else {
                enc_push(ctx, 27u);
                enc_push(ctx, 26u);
                if (ptr != AVR_X) enc_movw(ctx, 26u, avr_lo_reg(ptr));
                if (ins->width == 1u) {
                    enc_st_x(ctx, 30u);
                } else {
                    enc_st_x_inc(ctx, 30u);
                    enc_st_x(ctx, 31u);
                }
                enc_pop(ctx, 26u);
                enc_pop(ctx, 27u);
            }
            enc_pop(ctx, 0u);
            enc_out(ctx, AVR_IO_SREG, 0u);
            return true;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg old_r = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            uint8_t w = ins->width;
            enc_in(ctx, 0u, AVR_IO_SREG);
            enc_push(ctx, 0u);
            enc_cli(ctx);
            enc_movw(ctx, 30u, avr_lo_reg(ptr));
            if (w == 1u) {
                enc_ldd(ctx, avr_lo_reg(old_r), false, 0u);
                enc_mov(ctx, 26u, avr_lo_reg(old_r));
            } else {
                enc_ld_z_inc(ctx, avr_lo_reg(old_r));
                enc_ldd(ctx, avr_hi_reg(old_r), false, 0u);
                enc_movw(ctx, 26u, avr_lo_reg(old_r));
            }
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_ADD:
                    enc_add(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_adc(ctx, 27u, avr_hi_reg(val));
                    break;
                case PIR_RMW_SUB:
                    enc_sub(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_sbc(ctx, 27u, avr_hi_reg(val));
                    break;
                case PIR_RMW_AND:
                    enc_and(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_and(ctx, 27u, avr_hi_reg(val));
                    break;
                case PIR_RMW_OR:
                    enc_or(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_or(ctx, 27u, avr_hi_reg(val));
                    break;
                case PIR_RMW_XOR:
                    enc_eor(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_eor(ctx, 27u, avr_hi_reg(val));
                    break;
                case PIR_RMW_XCHG:
                    enc_movw(ctx, 26u, avr_lo_reg(val));
                    break;
                case PIR_RMW_NAND:
                    enc_and(ctx, 26u, avr_lo_reg(val));
                    enc_com(ctx, 26u);
                    if (w == 2u) {
                        enc_and(ctx, 27u, avr_hi_reg(val));
                        enc_com(ctx, 27u);
                    }
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_U: {
                    AvrBrCond br_keep = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? AVR_BR_LT
                                      : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? AVR_BR_GE
                                      : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? AVR_BR_LO
                                                                                 : AVR_BR_SH;
                    enc_cp(ctx, 26u, avr_lo_reg(val));
                    if (w == 2u) enc_cpc(ctx, 27u, avr_hi_reg(val));
                    enc_br_imm(ctx, br_keep, 1);
                    if (w == 1u) enc_mov(ctx, 26u, avr_lo_reg(val));
                    else         enc_movw(ctx, 26u, avr_lo_reg(val));
                    break;
                }
            }
            enc_movw(ctx, 30u, avr_lo_reg(ptr));
            if (w == 1u) {
                enc_std(ctx, false, 0u, 26u);
            } else {
                enc_st_z_inc(ctx, 26u);
                enc_std(ctx, false, 0u, 27u);
            }
            enc_pop(ctx, 0u);
            enc_out(ctx, AVR_IO_SREG, 0u);
            return true;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg old_r = ins->ops[0].u.preg, ok_r = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp_r = ins->ops[3].u.preg, des_r = ins->ops[4].u.preg;
            uint8_t w = ins->width;
            enc_in(ctx, 0u, AVR_IO_SREG);
            enc_push(ctx, 0u);
            enc_cli(ctx);
            enc_movw(ctx, 30u, avr_lo_reg(ptr));
            if (w == 1u) {
                enc_ldd(ctx, avr_lo_reg(old_r), false, 0u);
            } else {
                enc_ld_z_inc(ctx, avr_lo_reg(old_r));
                enc_ldd(ctx, avr_hi_reg(old_r), false, 0u);
            }
            enc_mov(ctx, avr_lo_reg(ok_r), 1u);
            enc_mov(ctx, avr_hi_reg(ok_r), 1u);
            enc_cp(ctx, avr_lo_reg(old_r), avr_lo_reg(exp_r));
            if (w == 2u) enc_cpc(ctx, avr_hi_reg(old_r), avr_hi_reg(exp_r));
            enc_br_imm(ctx, AVR_BR_NE, (w == 1u) ? 3 : 4);
            enc_movw(ctx, 30u, avr_lo_reg(ptr));
            if (w == 1u) {
                enc_std(ctx, false, 0u, avr_lo_reg(des_r));
            } else {
                enc_st_z_inc(ctx, avr_lo_reg(des_r));
                enc_std(ctx, false, 0u, avr_hi_reg(des_r));
            }
            enc_inc(ctx, avr_lo_reg(ok_r));
            enc_pop(ctx, 0u);
            enc_out(ctx, AVR_IO_SREG, 0u);
            return true;
        }

        case MI_AVR_JMP:
            enc_jmp_block(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t dst_b = redir_blk(ctx, ins->ops[1].u.block_id);
            if (ins->width == 1u) {
                enc_tst(ctx, avr_lo_reg(r));
            } else {
                enc_mov(ctx, 0u, avr_lo_reg(r));
                enc_or(ctx, 0u, avr_hi_reg(r));
            }
            AvrBrCond bt = (ins->op == MI_AVR_BR_NZ) ? AVR_BR_NE : AVR_BR_EQ;
            AvrBrCond bf = (ins->op == MI_AVR_BR_NZ) ? AVR_BR_EQ : AVR_BR_NE;
            avr_emit_cond_br(ctx, bt, bf, dst_b);
            return true;
        }

        case MI_AVR_BR_CMP: {
            AvrBrCond bt = AVR_BR_EQ, bf = AVR_BR_NE;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            if (ins->ops[1].kind == MOP_IMM) {
                emit_cmp_imm_and_cond(ctx, ins->ops[0].u.preg, MREG_NONE,
                                      (uint16_t)ins->ops[1].u.imm,
                                      ins->width, ins->ops[2].u.cond, &bt, &bf);
            } else {
                emit_cmp_and_cond(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                  ins->width, ins->ops[2].u.cond, &bt, &bf);
            }
            avr_emit_cond_br(ctx, bt, bf, dst_b);
            return true;
        }

        case MI_AVR_CALL:
            enc_call_sym(ctx, ins->ops[0].u.sym.name);
            return true;

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            if (fn_r != AVR_Z) enc_movw(ctx, 30u, avr_lo_reg(fn_r));
            enc_icall(ctx);
            return true;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            const MJTable *jt = &mf->jtables.data[jtid];

            if (idx != AVR_Z) enc_movw(ctx, 30u, avr_lo_reg(idx));
            enc_cpi(ctx, 30u, (uint8_t)(jt->num_entries & 0xFFu));
            enc_ldi(ctx, 26u, (uint8_t)((jt->num_entries >> 8u) & 0xFFu));
            enc_cpc(ctx, 31u, 26u);
            enc_br_imm(ctx, AVR_BR_LO, ctx->use_rjmp ? 1 : 2);
            enc_jmp_block(ctx, def_b);

            uint32_t jt_sym = ctx->jt_syms[jtid];
            uint64_t lo_pos = cur_pos(ctx);
            enc_ldi(ctx, 26u, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lo_pos, jt_sym, R_AVR_LO8_LDI_PM, 0);

            uint64_t hi_pos = cur_pos(ctx);
            enc_ldi(ctx, 27u, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, hi_pos, jt_sym, R_AVR_HI8_LDI_PM, 0);

            enc_add(ctx, 30u, 26u);
            enc_adc(ctx, 31u, 27u);
            enc_clr(ctx, 0u);
            enc_lsl(ctx, 30u);
            enc_rol(ctx, 31u);
            enc_rol(ctx, 0u);
            enc_out(ctx, AVR_IO_RAMPZ, 0u);
            enc_elpm_z_inc(ctx, 0u);
            enc_elpm_z(ctx, 31u);
            enc_mov(ctx, 30u, 0u);
            enc_ijmp(ctx);
            return true;
        }

        case MI_AVR_RET:
            enc_ret(ctx);
            return true;

        case MI_AVR_TRAP:
            enc_call_sym(ctx, "__pir_avr_trap");
            return true;

        default:
            pir_asm_unexpected_op("avr", ins->op);
            return false;
    }
}

static uint32_t avr_estimate_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_LI:          return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 4u;
        case MI_AVR_MOV:         return 1u;
        case MI_AVR_SYM_ADDR:    return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 3u;
        case MI_AVR_LD: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            bool pm = (ins->aux_id != 0u);
            if (!pm && disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + ((w == 1u) ? (ins->is_signed ? 4u : 1u) : 3u);
            }
            return 8u;
        }
        case MI_AVR_ST: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            if (disp >= 0 && disp + (int64_t)(w - 1u) <= 63 && ins->ops[0].u.preg != AVR_Z) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + w;
            }
            return 14u;
        }
        case MI_AVR_PUSH:        return 2u;
        case MI_AVR_POP:         return 2u;
        case MI_AVR_IN_SP:       return 2u;
        case MI_AVR_OUT_SP:      return 5u;
        case MI_AVR_ADJ_SP:      return 9u;
        case MI_AVR_ADD:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ADDI:        return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 3u : 4u;
        case MI_AVR_SUB:         return (ins->ops[0].u.preg == ins->ops[2].u.preg && ins->ops[0].u.preg != ins->ops[1].u.preg) ? 6u : (uint32_t)(1u + ins->width);
        case MI_AVR_MUL:         return (ins->width == 1u) ? 3u : 7u;
        case MI_AVR_MUL_WIDE:    return 26u;
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ANDI:
        case MI_AVR_ORI:         return 4u;
        case MI_AVR_XORI:        return 7u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t amt = (uint32_t)ins->ops[2].u.imm;
            if (ins->width == 2u && amt == 15u) return 6u;
            if (ins->width == 1u) return (amt == 7u) ? 4u : (1u + amt);
            if (amt >= 8u) return 5u + (amt - 8u);
            return 1u + 2u * amt;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 9u;
        case MI_AVR_FSHR16I:     return 15u;
        case MI_AVR_ADD_CY:      return 5u;
        case MI_AVR_ZEXT8:       return 2u;
        case MI_AVR_SEXT8:       return 4u;
        case MI_AVR_CMP_SET:     return (ins->ops[2].kind == MOP_PREG) ? 7u : 12u;
        case MI_AVR_SELECT:      return 6u;
        case MI_AVR_ATOMIC_LD:   return 13u;
        case MI_AVR_ATOMIC_ST:   return 13u;
        case MI_AVR_ATOMIC_RMW:  return 18u;
        case MI_AVR_ATOMIC_CAS:  return 19u;
        case MI_AVR_JMP:         return 2u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 5u;
        case MI_AVR_BR_CMP:
            if (ins->ops[1].kind == MOP_PREG) return 5u;
            if ((uint16_t)ins->ops[1].u.imm == 0u) return 5u;
            return 10u;
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_ICALL:       return 2u;
        case MI_AVR_SWITCH_TBL:  return 22u;
        case MI_AVR_RET:         return 1u;
        case MI_AVR_TRAP:        return 2u;
        default:                 return 8u;
    }
}

/* =========================================================================
 * CodeEmitter Vtable Implementation
 * ========================================================================= */

static PirObjSymBind avr_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool avr_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    AvrEncCtx *ctx = (AvrEncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool avr_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    AvrEncCtx *ctx = (AvrEncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx    = mf->fn_index;
    ctx->fix_len       = 0u;
    ctx->has_fn_anchor = false;
    ctx->fn_anchor_sym = 0u;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_word_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_word_off) abort();
    uint32_t est_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_word_off[b] = est_words;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_words += avr_estimate_inst_words(&blk->insts.data[j]);
        }
    }
    blk_word_off[nb]  = est_words;
    ctx->blk_word_off = blk_word_off;
    ctx->use_rjmp     = (est_words <= 1800u);

    /* Pre-create local jump-table symbols so MI_AVR_SWITCH_TBL can reference them before
     * the tables are emitted in .text right after the function body. */
    uint32_t *jt_syms = NULL;
    if (mf->jtables.len > 0u) {
        jt_syms = (uint32_t *)calloc(mf->jtables.len, sizeof(uint32_t));
        if (!jt_syms) abort();
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Lavr_jt_%u_%u", mf->fn_index, jt);
            jt_syms[jt] = pir_obj_find_or_add_sym(ctx->obj, jt_name, true);
        }
    }
    ctx->jt_syms  = jt_syms;
    ctx->jt_count = mf->jtables.len;

    /* Align function entry to 2 bytes (16-bit AVR instruction word alignment). */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, avr_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        blk_off[b]   = cur_pos(ctx);

        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_b = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n == 0u) continue;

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
                        invert_br     = true;
                        inv_tgt_blk   = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            /* Peephole: 32-bit ADD/SUB carry-chain fusion (exact parity with avr_asm.c). */
            if ((ins->op == MI_AVR_ADD || ins->op == MI_AVR_SUB) && ins->width == 2u) {
                uint32_t k1 = j + 1u;
                while (k1 < n && (blk->insts.data[k1].op == MI_NOP || (skip_last_jmp && k1 == last_idx))) k1++;
                uint32_t k2 = (k1 < n) ? (k1 + 1u) : n;
                while (k2 < n && (blk->insts.data[k2].op == MI_NOP || (skip_last_jmp && k2 == last_idx))) k2++;
                if (k2 < n) {
                    const MInst *i1 = &blk->insts.data[k1];
                    const MInst *i2 = &blk->insts.data[k2];
                    if (ins->op == MI_AVR_ADD && i1->op == MI_AVR_ADD && i1->width == 2u &&
                        i2->op == MI_AVR_ADD_CY && !i2->is_signed) {
                        MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                        MPReg h0   = i1->ops[0].u.preg,  a_hi = i1->ops[1].u.preg,  b_hi = i1->ops[2].u.preg;
                        MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                        MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                        if (h0_2 == h0 && d_hi == h0 &&
                            ca == d_lo && (cb == a_lo || cb == b_lo) && cb != d_lo &&
                            h0 != ca && h0 != cb &&
                            d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                            MPReg rhs_lo = (d_lo == b_lo) ? a_lo : b_lo;
                            if (d_lo != a_lo && d_lo != b_lo) {
                                enc_movw(ctx, avr_lo_reg(d_lo), avr_lo_reg(a_lo));
                            }
                            enc_add(ctx, avr_lo_reg(d_lo), avr_lo_reg(rhs_lo));
                            enc_adc(ctx, avr_hi_reg(d_lo), avr_hi_reg(rhs_lo));
                            MPReg rhs_hi = (d_hi == b_hi) ? a_hi : b_hi;
                            if (d_hi != a_hi && d_hi != b_hi) {
                                enc_movw(ctx, avr_lo_reg(d_hi), avr_lo_reg(a_hi));
                            }
                            enc_adc(ctx, avr_lo_reg(d_hi), avr_lo_reg(rhs_hi));
                            enc_adc(ctx, avr_hi_reg(d_hi), avr_hi_reg(rhs_hi));
                            j = k2;
                            continue;
                        }
                    } else if (ins->op == MI_AVR_SUB && i1->op == MI_AVR_SUB && i1->width == 2u &&
                               i2->op == MI_AVR_ADD_CY && i2->is_signed) {
                        MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                        MPReg h0   = i1->ops[0].u.preg,  a_hi = i1->ops[1].u.preg,  b_hi = i1->ops[2].u.preg;
                        MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                        MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                        if (h0_2 == h0 && d_hi == h0 &&
                            ca == a_lo && cb == b_lo && a_lo != b_lo &&
                            d_lo != a_lo && d_lo != b_lo &&
                            h0 != a_lo && h0 != b_lo &&
                            d_lo != a_hi && d_lo != b_hi && d_hi != d_lo &&
                            (d_hi != b_hi || d_hi == a_hi)) {
                            if (d_lo != a_lo) {
                                enc_movw(ctx, avr_lo_reg(d_lo), avr_lo_reg(a_lo));
                            }
                            enc_sub(ctx, avr_lo_reg(d_lo), avr_lo_reg(b_lo));
                            enc_sbc(ctx, avr_hi_reg(d_lo), avr_hi_reg(b_lo));
                            if (d_hi != a_hi) {
                                enc_movw(ctx, avr_lo_reg(d_hi), avr_lo_reg(a_hi));
                            }
                            enc_sbc(ctx, avr_lo_reg(d_hi), avr_lo_reg(b_hi));
                            enc_sbc(ctx, avr_hi_reg(d_hi), avr_hi_reg(b_hi));
                            j = k2;
                            continue;
                        }
                    }
                }
            }

            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    AvrBrCond bt = AVR_BR_EQ, bf = AVR_BR_NE;
                    MCond inv_cc = pir_asm_invert_cond(ins->ops[2].u.cond);
                    if (ins->ops[1].kind == MOP_IMM) {
                        emit_cmp_imm_and_cond(ctx, ins->ops[0].u.preg, MREG_NONE,
                                              (uint16_t)ins->ops[1].u.imm,
                                              ins->width, inv_cc, &bt, &bf);
                    } else {
                        emit_cmp_and_cond(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                          ins->width, inv_cc, &bt, &bf);
                    }
                    avr_emit_cond_br(ctx, bt, bf, inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    MPReg r = ins->ops[0].u.preg;
                    if (ins->width == 1u) {
                        enc_tst(ctx, avr_lo_reg(r));
                    } else {
                        enc_mov(ctx, 0u, avr_lo_reg(r));
                        enc_or(ctx, 0u, avr_hi_reg(r));
                    }
                    AvrBrCond bt = (ins->op == MI_AVR_BR_NZ) ? AVR_BR_EQ : AVR_BR_NE;
                    AvrBrCond bf = (ins->op == MI_AVR_BR_NZ) ? AVR_BR_NE : AVR_BR_EQ;
                    avr_emit_cond_br(ctx, bt, bf, inv_tgt_blk);
                    continue;
                }
            }

            ok = encode_inst(ctx, mf, ins);
        }
    }

    /* Patch intra-function branch/jump fixups. */
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const AvrFixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == AVR_FIX_BR7) {
            int64_t delta_bytes = (int64_t)dst - (int64_t)(fx->pos + 2u);
            if ((delta_bytes & 1) != 0) { ok = false; break; }
            int64_t k = delta_bytes / 2;
            if (k < -64 || k > 63) { ok = false; break; }
            uint16_t w = (uint16_t)(fx->base_op | (((uint16_t)(int16_t)k & 0x7Fu) << 3u));
            pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, fx->pos, w);
        } else if (fx->kind == AVR_FIX_RJMP12) {
            int64_t delta_bytes = (int64_t)dst - (int64_t)(fx->pos + 2u);
            if ((delta_bytes & 1) != 0) { ok = false; break; }
            int64_t k = delta_bytes / 2;
            if (k < -2048 || k > 2047) { ok = false; break; }
            uint16_t w = (uint16_t)(0xC000u | ((uint16_t)(int16_t)k & 0x0FFFu));
            pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, fx->pos, w);
        } else {
            uint32_t anchor = avr_get_fn_anchor(ctx, mf->fn_index, fn_start);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos, anchor,
                                  R_AVR_CALL, (int64_t)(dst - fn_start));
        }
    }

    /* Emit Flash jump tables (.short pm(target)) right after function body in .text. */
    if (ok && mf->jtables.len > 0u) {
        pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
        uint32_t anchor = avr_get_fn_anchor(ctx, mf->fn_index, fn_start);
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            const MJTable *t = &mf->jtables.data[jt];
            uint64_t jt_off = cur_pos(ctx);
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Lavr_jt_%u_%u", mf->fn_index, jt);
            (void)pir_obj_define_sym(ctx->obj, jt_name, true, ctx->cur_sec, jt_off,
                                     (uint64_t)t->num_entries * 2u,
                                     PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < t->num_entries; ++k) {
                uint64_t eoff = cur_pos(ctx);
                pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, 0u);
                uint32_t tb = redir_blk(ctx, t->targets[k]);
                pir_obj_add_reloc(ctx->obj, ctx->cur_sec, eoff, anchor,
                                  PIR_REL_ABS16_PM, (int64_t)(blk_off[tb] - fn_start));
            }
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->jt_syms      = NULL;
    ctx->jt_count     = 0u;
    ctx->blk_redir    = NULL;
    ctx->blk_word_off = NULL;
    ctx->use_rjmp     = false;
    free(jt_syms);
    free(blk_off);
    free(blk_word_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool avr_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                 const PirTargetSpec *target) {
    AvrEncCtx *ctx = (AvrEncCtx *)em->ctx;
    bool has_progmem = false;
    bool explicit_rw_progmem = false;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->linkage != PIR_LINK_EXTERN && g->addrspace == 1u &&
            (!g->section || g->section[0] == '\0')) {
            has_progmem = true;
        }
        if (g->linkage != PIR_LINK_EXTERN && g->section &&
            strcmp(g->section, ".progmem.data") == 0 && g->seg != PIR_GSEG_RODATA) {
            explicit_rw_progmem = true;
        }
    }
    bool ok = false;
    if (!has_progmem) {
        ok = pir_obj_emit_globals(ctx->obj, mod, target);
    } else {
        /* Route AVR addrspace(1) globals into .progmem.data ("a",@progbits) in Flash
         * so lpm loads match asm_common.c + runtime/avr_mega1280.ld. */
        PirModule mod_copy = *mod;
        PirGlobal *gcopy = (PirGlobal *)malloc((size_t)mod->globals.len * sizeof(PirGlobal));
        if (!gcopy) abort();
        memcpy(gcopy, mod->globals.data, (size_t)mod->globals.len * sizeof(PirGlobal));
        for (uint32_t i = 0u; i < mod->globals.len; ++i) {
            if (gcopy[i].linkage != PIR_LINK_EXTERN && gcopy[i].addrspace == 1u &&
                (!gcopy[i].section || gcopy[i].section[0] == '\0')) {
                gcopy[i].section = ".progmem.data";
                gcopy[i].seg     = PIR_GSEG_RODATA;
            }
        }
        mod_copy.globals.data = gcopy;
        ok = pir_obj_emit_globals(ctx->obj, &mod_copy, target);
        free(gcopy);
    }
    /* obj_buf.c marks custom sections with pointer relocations as is_write=true;
     * .progmem.data lives in read-only Flash ("a",@progbits), so clear SHF_WRITE. */
    if (ok && !explicit_rw_progmem) {
        for (uint32_t i = 0u; i < ctx->obj->sec_len; ++i) {
            PirObjSec *s = &ctx->obj->secs[i];
            if (s->kind == PIR_SEC_CUSTOM && s->name &&
                strcmp(s->name, ".progmem.data") == 0) {
                s->is_write = false;
                break;
            }
        }
    }
    return ok;
}

static bool avr_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    AvrEncCtx *ctx = (AvrEncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_avr_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_avr_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    AvrEncCtx *ctx = (AvrEncCtx *)calloc(1u, sizeof(AvrEncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = avr_obj_emit_header;
    em->emit_function      = avr_obj_emit_function;
    em->emit_globals       = avr_obj_emit_globals;
    em->emit_module_footer = avr_obj_emit_footer;
}

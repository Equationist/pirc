/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Microchip PIC18 (PIC18F4520 / PIC18F46K22, pic18-unknown-elf) Direct ELF32
 * Little-Endian Machine-Code Binary Encoder.
 *
 * Consumes MIR produced by pir_pic_isel_func + pir_regalloc_run +
 * pir_pic_frame_lower and emits exact DS39631E Table 24-2 16-bit/32-bit PIC18
 * machine-code instruction words directly into PirObj (ELF32 LE, EM_MCHP_PIC,
 * e_flags=18, SHT_RELA).
 *
 * Register file (Access Bank a=0, zero bank switching):
 *   R0L/R0H .. R7L/R7H (0x000..0x00F): 8 allocatable 16-bit GP pairs
 *   T0L/T0H .. T2L/T2H (0x010..0x015): 3 caller-saved regalloc scratch pairs
 *   AT0 .. AT9         (0x016..0x01F): emitter internal scratch bytes
 * Hardware SFRs (Access Bank a=0, 12-bit 0xFD8..0xFFA -> f = addr & 0xFF):
 *   FSR1L/FSR1H : software data stack pointer (SP)
 *   FSR2L/FSR2H : frame pointer (FP, used only when use_fp)
 *   FSR0L/FSR0H : indirect memory pointer (with INDF0/POSTINC0/PLUSW0)
 *   PRODL/PRODH : 1-TCY 8x8->16 hardware multiplier outputs (MULWF/MULLW)
 *   WREG, STATUS (N,OV,Z,DC,C), PCL, PCLATH
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * PIC18 ELF32 Relocation Types (SHT_RELA, EM_MCHP_PIC = 204, e_flags = 18)
 *
 *   PIR_REL_ABS16  : 16-bit data/code address in .rodata/.data
 *   R_PIC18_CALL20 : 32-bit CALL sym (0xEC00 | (w & 0xFF), 0xF000 | ((w >> 8) & 0xFFF))
 *   R_PIC18_GOTO20 : 32-bit GOTO sym (0xEF00 | (w & 0xFF), 0xF000 | ((w >> 8) & 0xFFF))
 *   R_PIC18_LO8    : 16-bit MOVLW lo8(sym + addend) (patches low 8 bits of 0x0E00)
 *   R_PIC18_HI8    : 16-bit MOVLW hi8(sym + addend) (patches low 8 bits of 0x0E00)
 *   R_PIC18_LFSR12 : 32-bit LFSR f, sym + addend (patches 12-bit addr across 2 words)
 * ========================================================================= */

#define R_PIC18_CALL20 10u
#define R_PIC18_GOTO20 11u
#define R_PIC18_LO8    12u
#define R_PIC18_HI8    13u
#define R_PIC18_LFSR12 14u

/* =========================================================================
 * PIC18 Access Bank Register & SFR 12-Bit Addresses
 * ========================================================================= */

#define PIC_AT0 0x016u
#define PIC_AT1 0x017u
#define PIC_AT2 0x018u
#define PIC_AT3 0x019u

#define PIC_SFR_STATUS   0xFD8u
#define PIC_SFR_FSR2L    0xFD9u
#define PIC_SFR_FSR2H    0xFDAu
#define PIC_SFR_PLUSW2   0xFDBu
#define PIC_SFR_PREINC2  0xFDCu
#define PIC_SFR_POSTDEC2 0xFDDu
#define PIC_SFR_POSTINC2 0xFDEu
#define PIC_SFR_INDF2    0xFDFu

#define PIC_SFR_FSR1L    0xFE1u
#define PIC_SFR_FSR1H    0xFE2u
#define PIC_SFR_PLUSW1   0xFE3u
#define PIC_SFR_PREINC1  0xFE4u
#define PIC_SFR_POSTDEC1 0xFE5u
#define PIC_SFR_POSTINC1 0xFE6u
#define PIC_SFR_INDF1    0xFE7u

#define PIC_SFR_WREG     0xFE8u
#define PIC_SFR_FSR0L    0xFE9u
#define PIC_SFR_FSR0H    0xFEAu
#define PIC_SFR_PLUSW0   0xFEBu
#define PIC_SFR_PREINC0  0xFECu
#define PIC_SFR_POSTDEC0 0xFEDu
#define PIC_SFR_POSTINC0 0xFEEu
#define PIC_SFR_INDF0    0xFEFu

#define PIC_SFR_PRODL    0xFF3u
#define PIC_SFR_PRODH    0xFF4u
#define PIC_SFR_PCL      0xFF9u
#define PIC_SFR_PCLATH   0xFFAu

/* Byte-oriented instruction destination select bit (d) */
#define PIC_W 0u /* result -> WREG */
#define PIC_F 1u /* result -> file register f */

/* Conditional branch 16-bit opcode bases (0xE000..0xE700, 8-bit signed word disp) */
#define PIC18_BZ   0xE000u
#define PIC18_BNZ  0xE100u
#define PIC18_BC   0xE200u
#define PIC18_BNC  0xE300u
#define PIC18_BOV  0xE400u
#define PIC18_BNOV 0xE500u
#define PIC18_BN   0xE600u
#define PIC18_BNN  0xE700u

/* =========================================================================
 * Encoder Context, Fixups & Branch Targets
 * ========================================================================= */

typedef enum {
    PIC18_FIX_BCC8_BLK = 0, /* 16-bit Bcc to block_id ([-128, +127] words) */
    PIC18_FIX_BRA11_BLK,    /* 16-bit BRA to block_id ([-1024, +1023] words) */
    PIC18_FIX_GOTO20_BLK,   /* 32-bit GOTO to block_id (R_PIC18_GOTO20 via .Lfn<idx>) */
} Pic18FixKind;

typedef struct {
    Pic18FixKind kind;
    uint64_t     pos;      /* byte offset within cur_sec */
    uint32_t     target_b; /* redirected block ID */
    uint16_t     bcc_base; /* 0xE000..0xE700 for PIC18_FIX_BCC8_BLK */
} Pic18Fixup;

typedef struct {
    bool     is_blk;
    uint32_t blk_id;
    uint64_t patch_pos[4];
    uint16_t patch_base[4]; /* 0xD000 for BRA, or PIC18_B* for Bcc */
    uint32_t patch_cnt;
} Pic18BrTarget;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    const uint32_t      *jt_syms;
    uint32_t             jt_count;
    bool                 use_short_br; /* emit 1-word Bcc ([-128, +127] words) */
    bool                 use_bra;      /* emit 1-word BRA ([-1024, +1023] words) */
    bool                 encode_err;

    /* Intra-block FSR0 value tracking: FSR0 == fsr0_base + fsr0_disp. */
    bool                 fsr0_valid;
    MPReg                fsr0_base;
    int16_t              fsr0_disp;

    /* Per-function block branch fixups */
    Pic18Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} Pic18EncCtx;

/* =========================================================================
 * Register, Section & Fixup Helpers
 * ========================================================================= */

static uint16_t rlo(MPReg r) {
    static const uint16_t ADDR[16] = {
        0x000u, 0x002u, 0x004u, 0x006u, 0x008u, 0x00Au, 0x00Cu, 0x00Eu,
        0x010u, 0x012u, 0x014u, PIC_SFR_FSR2L, PIC_SFR_FSR1L,
        0x000u, 0x000u, 0x000u
    };
    return ADDR[(uint32_t)r & 15u];
}

static uint16_t rhi(MPReg r) {
    static const uint16_t ADDR[16] = {
        0x001u, 0x003u, 0x005u, 0x007u, 0x009u, 0x00Bu, 0x00Du, 0x00Fu,
        0x011u, 0x013u, 0x015u, PIC_SFR_FSR2H, PIC_SFR_FSR1H,
        0x001u, 0x001u, 0x001u
    };
    return ADDR[(uint32_t)r & 15u];
}

static void fsr0_invalidate_all(Pic18EncCtx *ctx) {
    ctx->fsr0_valid = false;
}

static void fsr0_invalidate_reg(Pic18EncCtx *ctx, MPReg r) {
    if (ctx->fsr0_valid && ctx->fsr0_base == r) ctx->fsr0_valid = false;
}

static uint32_t redir_blk(const Pic18EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Pic18EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit16(Pic18EncCtx *ctx, uint16_t word) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, word);
}

static void add_fixup(Pic18EncCtx *ctx, Pic18FixKind kind, uint64_t pos,
                      uint32_t target_b, uint16_t bcc_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Pic18Fixup *nf = (Pic18Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Pic18Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Pic18Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->bcc_base = bcc_base;
}

static MCond pic18_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LE: return MCOND_GT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_LS: return MCOND_HI;
        case MCOND_HI: return MCOND_LS;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return cc;
}

/* =========================================================================
 * PIC18 DS39631E Table 24-2 16-Bit & 32-Bit Instruction Encoders
 * (All file-register ops use Access Bank a=0, f = addr12 & 0xFF)
 * ========================================================================= */

/* Full PIC18 opcode reference macros (including auxiliary instructions) */
#define PIC18_OP_NOP           0x0000u
#define PIC18_OP_TBLRD         0x0008u /* TBLRD*  */
#define PIC18_OP_TBLRD_INC     0x0009u /* TBLRD*+ */
#define PIC18_OP_TBLRD_DEC     0x000Au /* TBLRD*- */
#define PIC18_OP_TBLRD_PRE     0x000Bu /* TBLRD+* */
#define PIC18_OP_RETURN(s)     ((uint16_t)(0x0012u | ((s) & 1u)))
#define PIC18_OP_RESET         0x00FFu /* software RESET / TRAP */

#define PIC18_OP_SUBLW(k)      ((uint16_t)(0x0800u | ((k) & 0xFFu)))
#define PIC18_OP_IORLW(k)      ((uint16_t)(0x0900u | ((k) & 0xFFu)))
#define PIC18_OP_XORLW(k)      ((uint16_t)(0x0A00u | ((k) & 0xFFu)))
#define PIC18_OP_ANDLW(k)      ((uint16_t)(0x0B00u | ((k) & 0xFFu)))
#define PIC18_OP_RETLW(k)      ((uint16_t)(0x0C00u | ((k) & 0xFFu)))
#define PIC18_OP_MULLW(k)      ((uint16_t)(0x0D00u | ((k) & 0xFFu)))
#define PIC18_OP_MOVLW(k)      ((uint16_t)(0x0E00u | ((k) & 0xFFu)))
#define PIC18_OP_ADDLW(k)      ((uint16_t)(0x0F00u | ((k) & 0xFFu)))

#define PIC18_OP_INCFSZ(f, d)  ((uint16_t)(0x3C00u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_RRNCF(f, d)   ((uint16_t)(0x4000u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_RLNCF(f, d)   ((uint16_t)(0x4400u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_INFSNZ(f, d)  ((uint16_t)(0x4800u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_DCFSNZ(f, d)  ((uint16_t)(0x4C00u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_SUBFWB(f, d)  ((uint16_t)(0x5400u | (((uint16_t)(d) & 1u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_CPFSLT(f)     ((uint16_t)(0x6000u | ((f) & 0xFFu)))
#define PIC18_OP_CPFSGT(f)     ((uint16_t)(0x6400u | ((f) & 0xFFu)))
#define PIC18_OP_TSTFSZ(f)     ((uint16_t)(0x6600u | ((f) & 0xFFu)))
#define PIC18_OP_NEGF(f)       ((uint16_t)(0x6C00u | ((f) & 0xFFu)))
#define PIC18_OP_BTG(f, b)     ((uint16_t)(0x7000u | (((uint16_t)(b) & 7u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_BSF(f, b)     ((uint16_t)(0x8000u | (((uint16_t)(b) & 7u) << 9u) | ((f) & 0xFFu)))
#define PIC18_OP_RCALL(n11)    ((uint16_t)(0xD800u | ((uint32_t)(n11) & 0x7FFu)))
#define PIC18_OP_LFSR_W0(f, k) ((uint16_t)(0xEE00u | (((uint16_t)(f) & 3u) << 4u) | (((k) >> 8u) & 0x0Fu)))
#define PIC18_OP_LFSR_W1(k)    ((uint16_t)(0xF000u | ((k) & 0xFFu)))

/* Special / Control instructions */
static uint16_t pic18_return(uint8_t s) { return PIC18_OP_RETURN(s); }
static uint16_t pic18_reset(void)       { return PIC18_OP_RESET; }

/* Literal operations */
static uint16_t pic18_xorlw(uint8_t k)  { return PIC18_OP_XORLW(k); }
static uint16_t pic18_andlw(uint8_t k)  { return PIC18_OP_ANDLW(k); }
static uint16_t pic18_mullw(uint8_t k)  { return PIC18_OP_MULLW(k); }
static uint16_t pic18_movlw(uint8_t k)  { return PIC18_OP_MOVLW(k); }

/* Byte-oriented file register operations (a = 0: Access Bank) */
static uint16_t pic18_fda(uint16_t base, uint16_t f, uint8_t d) {
    return (uint16_t)(base | (((uint16_t)d & 1u) << 9u) | (f & 0xFFu));
}
static uint16_t pic18_fa(uint16_t base, uint16_t f) {
    return (uint16_t)(base | (f & 0xFFu));
}

static uint16_t pic18_mulwf(uint16_t f)             { return pic18_fa(0x0200u, f); }
static uint16_t pic18_decf(uint16_t f, uint8_t d)   { return pic18_fda(0x0400u, f, d); }
static uint16_t pic18_iorwf(uint16_t f, uint8_t d)  { return pic18_fda(0x1000u, f, d); }
static uint16_t pic18_andwf(uint16_t f, uint8_t d)  { return pic18_fda(0x1400u, f, d); }
static uint16_t pic18_xorwf(uint16_t f, uint8_t d)  { return pic18_fda(0x1800u, f, d); }
static uint16_t pic18_comf(uint16_t f, uint8_t d)   { return pic18_fda(0x1C00u, f, d); }
static uint16_t pic18_addwfc(uint16_t f, uint8_t d) { return pic18_fda(0x2000u, f, d); }
static uint16_t pic18_addwf(uint16_t f, uint8_t d)  { return pic18_fda(0x2400u, f, d); }
static uint16_t pic18_incf(uint16_t f, uint8_t d)   { return pic18_fda(0x2800u, f, d); }
static uint16_t pic18_decfsz(uint16_t f, uint8_t d) { return pic18_fda(0x2C00u, f, d); }
static uint16_t pic18_rrcf(uint16_t f, uint8_t d)   { return pic18_fda(0x3000u, f, d); }
static uint16_t pic18_rlcf(uint16_t f, uint8_t d)   { return pic18_fda(0x3400u, f, d); }
static uint16_t pic18_swapf(uint16_t f, uint8_t d)  { return pic18_fda(0x3800u, f, d); }
static uint16_t pic18_movf(uint16_t f, uint8_t d)   { return pic18_fda(0x5000u, f, d); }
static uint16_t pic18_subwfb(uint16_t f, uint8_t d) { return pic18_fda(0x5800u, f, d); }
static uint16_t pic18_subwf(uint16_t f, uint8_t d)  { return pic18_fda(0x5C00u, f, d); }
static uint16_t pic18_cpfseq(uint16_t f)            { return pic18_fa(0x6200u, f); }
static uint16_t pic18_setf(uint16_t f)              { return pic18_fa(0x6800u, f); }
static uint16_t pic18_clrf(uint16_t f)              { return pic18_fa(0x6A00u, f); }
static uint16_t pic18_movwf(uint16_t f)             { return pic18_fa(0x6E00u, f); }

/* Bit-oriented file register operations (a = 0: Access Bank) */
static uint16_t pic18_bit(uint16_t base, uint16_t f, uint8_t b) {
    return (uint16_t)(base | (((uint16_t)b & 7u) << 9u) | (f & 0xFFu));
}

static uint16_t pic18_bcf(uint16_t f, uint8_t b)   { return pic18_bit(0x9000u, f, b); }
static uint16_t pic18_btfss(uint16_t f, uint8_t b) { return pic18_bit(0xA000u, f, b); }
static uint16_t pic18_btfsc(uint16_t f, uint8_t b) { return pic18_bit(0xB000u, f, b); }

/* Relative branch encodings (word offsets from PC+2) */
static uint16_t pic18_bra(int32_t disp_words) {
    return (uint16_t)(0xD000u | ((uint32_t)disp_words & 0x7FFu));
}
static uint16_t pic18_bcc(uint16_t base, int32_t disp_words) {
    return (uint16_t)(base | ((uint32_t)disp_words & 0xFFu));
}

/* 32-bit 2-word instructions */
static void emit_movff(Pic18EncCtx *ctx, uint16_t fs12, uint16_t fd12) {
    emit16(ctx, (uint16_t)(0xC000u | (fs12 & 0xFFFu)));
    emit16(ctx, (uint16_t)(0xF000u | (fd12 & 0xFFFu)));
}

static void emit_call_sym(Pic18EncCtx *ctx, uint32_t sym_idx, int64_t addend) {
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, 0xEC00u);
    emit16(ctx, 0xF000u);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, R_PIC18_CALL20, addend);
}

static void emit_movlw_reloc(Pic18EncCtx *ctx, uint32_t sym_idx,
                             uint32_t reloc_type, int64_t addend) {
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, pic18_movlw(0u));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, reloc_type, addend);
}

/* =========================================================================
 * Branch Patching & Target Abstraction (Block vs. Inline Forward Label)
 * ========================================================================= */

static bool patch_bcc(Pic18EncCtx *ctx, uint64_t br_pos, uint16_t bcc_base, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -128 || disp > 127) return false;
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, br_pos, pic18_bcc(bcc_base, (int32_t)disp));
    return true;
}

static bool patch_bra(Pic18EncCtx *ctx, uint64_t br_pos, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -1024 || disp > 1023) return false;
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, br_pos, pic18_bra((int32_t)disp));
    return true;
}

static Pic18BrTarget br_target_blk(uint32_t blk_id) {
    Pic18BrTarget t;
    memset(&t, 0, sizeof(t));
    t.is_blk = true;
    t.blk_id = blk_id;
    return t;
}

static Pic18BrTarget br_target_inline(void) {
    Pic18BrTarget t;
    memset(&t, 0, sizeof(t));
    t.is_blk = false;
    return t;
}

static void emit_tgt_bra(Pic18EncCtx *ctx, Pic18BrTarget *tgt) {
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, pic18_bra(0));
    if (tgt->is_blk) {
        add_fixup(ctx, PIC18_FIX_BRA11_BLK, pos, tgt->blk_id, 0u);
    } else {
        if (tgt->patch_cnt >= 4u) abort();
        tgt->patch_pos[tgt->patch_cnt]  = pos;
        tgt->patch_base[tgt->patch_cnt] = 0xD000u;
        tgt->patch_cnt++;
    }
}

static void emit_tgt_goto(Pic18EncCtx *ctx, Pic18BrTarget *tgt) {
    if (!tgt->is_blk) {
        /* Inline forward labels are always within a few words; BRA always fits. */
        emit_tgt_bra(ctx, tgt);
        return;
    }
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, 0xEF00u);
    emit16(ctx, 0xF000u);
    add_fixup(ctx, PIC18_FIX_GOTO20_BLK, pos, tgt->blk_id, 0u);
}

static void emit_tgt_jmp(Pic18EncCtx *ctx, Pic18BrTarget *tgt, bool use_bra) {
    if (use_bra) emit_tgt_bra(ctx, tgt);
    else         emit_tgt_goto(ctx, tgt);
}

static void emit_tgt_bcc(Pic18EncCtx *ctx, uint16_t bcc_base, Pic18BrTarget *tgt) {
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, pic18_bcc(bcc_base, 0));
    if (tgt->is_blk) {
        add_fixup(ctx, PIC18_FIX_BCC8_BLK, pos, tgt->blk_id, bcc_base);
    } else {
        if (tgt->patch_cnt >= 4u) abort();
        tgt->patch_pos[tgt->patch_cnt]  = pos;
        tgt->patch_base[tgt->patch_cnt] = bcc_base;
        tgt->patch_cnt++;
    }
}

static void bind_inline_target(Pic18EncCtx *ctx, const Pic18BrTarget *tgt) {
    uint64_t dst = cur_pos(ctx);
    for (uint32_t i = 0u; i < tgt->patch_cnt; ++i) {
        bool ok;
        if (tgt->patch_base[i] == 0xD000u) {
            ok = patch_bra(ctx, tgt->patch_pos[i], dst);
        } else {
            ok = patch_bcc(ctx, tgt->patch_pos[i], tgt->patch_base[i], dst);
        }
        if (!ok) ctx->encode_err = true;
    }
}

/* =========================================================================
 * Code Generation Helpers (100% Parity with pic18_asm.c)
 * ========================================================================= */

static void emit_mov_pair(Pic18EncCtx *ctx, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    emit_movff(ctx, rlo(s), rlo(d));
    if (w >= 2u) emit_movff(ctx, rhi(s), rhi(d));
}

static void emit_li_byte(Pic18EncCtx *ctx, uint16_t dst, uint8_t v) {
    if (v == 0u) {
        emit16(ctx, pic18_clrf(dst));
    } else if (v == 0xFFu) {
        emit16(ctx, pic18_setf(dst));
    } else {
        emit16(ctx, pic18_movlw(v));
        emit16(ctx, pic18_movwf(dst));
    }
}

static void emit_li_pair(Pic18EncCtx *ctx, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(ctx, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u && lo != 0xFFu) {
            emit16(ctx, pic18_movwf(rhi(d)));
        } else {
            emit_li_byte(ctx, rhi(d), hi);
        }
    }
}

static void emit_addi(Pic18EncCtx *ctx, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    uint8_t lo = (uint8_t)(k & 0xFFu);
    uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
    if (w == 1u) {
        if (lo == 0u) {
            emit_mov_pair(ctx, d, s, 1u);
        } else if (lo == 1u) {
            if (d == s) {
                emit16(ctx, pic18_incf(rlo(d), PIC_F));
            } else {
                emit16(ctx, pic18_incf(rlo(s), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
            }
        } else if (lo == 0xFFu) {
            if (d == s) {
                emit16(ctx, pic18_decf(rlo(d), PIC_F));
            } else {
                emit16(ctx, pic18_decf(rlo(s), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
            }
        } else {
            emit16(ctx, pic18_movlw(lo));
            if (d == s) {
                emit16(ctx, pic18_addwf(rlo(d), PIC_F));
            } else {
                emit16(ctx, pic18_addwf(rlo(s), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
            }
        }
        return;
    }
    if (k == 0u) {
        emit_mov_pair(ctx, d, s, 2u);
        return;
    }
    if (k == 1u && d == s) {
        emit16(ctx, pic18_incf(rlo(d), PIC_F));
        emit16(ctx, pic18_btfsc(PIC_SFR_STATUS, 2u));
        emit16(ctx, pic18_incf(rhi(d), PIC_F));
        return;
    }
    if (k == 0xFFFFu && d == s) {
        emit16(ctx, pic18_movlw(1u));
        emit16(ctx, pic18_subwf(rlo(d), PIC_F));
        emit16(ctx, pic18_btfss(PIC_SFR_STATUS, 0u));
        emit16(ctx, pic18_decf(rhi(d), PIC_F));
        return;
    }
    if (lo == 0u) {
        if (d != s) emit_movff(ctx, rlo(s), rlo(d));
        if (hi == 1u) {
            if (d == s) {
                emit16(ctx, pic18_incf(rhi(d), PIC_F));
            } else {
                emit16(ctx, pic18_incf(rhi(s), PIC_W));
                emit16(ctx, pic18_movwf(rhi(d)));
            }
        } else if (hi == 0xFFu) {
            if (d == s) {
                emit16(ctx, pic18_decf(rhi(d), PIC_F));
            } else {
                emit16(ctx, pic18_decf(rhi(s), PIC_W));
                emit16(ctx, pic18_movwf(rhi(d)));
            }
        } else {
            emit16(ctx, pic18_movlw(hi));
            if (d == s) {
                emit16(ctx, pic18_addwf(rhi(d), PIC_F));
            } else {
                emit16(ctx, pic18_addwf(rhi(s), PIC_W));
                emit16(ctx, pic18_movwf(rhi(d)));
            }
        }
        return;
    }
    emit16(ctx, pic18_movlw(lo));
    if (d == s) {
        emit16(ctx, pic18_addwf(rlo(d), PIC_F));
        emit16(ctx, pic18_movlw(hi));
        emit16(ctx, pic18_addwfc(rhi(d), PIC_F));
    } else {
        emit16(ctx, pic18_addwf(rlo(s), PIC_W));
        emit16(ctx, pic18_movwf(rlo(d)));
        emit16(ctx, pic18_movlw(hi));
        emit16(ctx, pic18_addwfc(rhi(s), PIC_W));
        emit16(ctx, pic18_movwf(rhi(d)));
    }
}

/* Load FSR0 = base + disp (16-bit). */
static void emit_load_fsr0(Pic18EncCtx *ctx, MPReg base, int16_t disp) {
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t delta = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (delta == 0) return;
        if (delta == 1) {
            emit16(ctx, pic18_movf(PIC_SFR_POSTINC0, PIC_W));
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == -1) {
            emit16(ctx, pic18_movf(PIC_SFR_POSTDEC0, PIC_W));
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == 2) {
            emit16(ctx, pic18_movf(PIC_SFR_POSTINC0, PIC_W));
            emit16(ctx, pic18_movf(PIC_SFR_POSTINC0, PIC_W));
            ctx->fsr0_disp = disp;
            return;
        }
        if (delta == -2) {
            emit16(ctx, pic18_movf(PIC_SFR_POSTDEC0, PIC_W));
            emit16(ctx, pic18_movf(PIC_SFR_POSTDEC0, PIC_W));
            ctx->fsr0_disp = disp;
            return;
        }
    }
    uint16_t d = (uint16_t)disp;
    if (d == 0u) {
        emit_movff(ctx, rlo(base), PIC_SFR_FSR0L);
        emit_movff(ctx, rhi(base), PIC_SFR_FSR0H);
    } else {
        uint8_t lo = (uint8_t)(d & 0xFFu);
        uint8_t hi = (uint8_t)((d >> 8u) & 0xFFu);
        if (lo == 0u) {
            emit_movff(ctx, rlo(base), PIC_SFR_FSR0L);
            emit16(ctx, pic18_movlw(hi));
            emit16(ctx, pic18_addwf(rhi(base), PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_FSR0H));
        } else {
            emit16(ctx, pic18_movlw(lo));
            emit16(ctx, pic18_addwf(rlo(base), PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_FSR0L));
            emit16(ctx, pic18_movlw(hi));
            emit16(ctx, pic18_addwfc(rhi(base), PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_FSR0H));
        }
    }
    ctx->fsr0_valid = true;
    ctx->fsr0_base  = base;
    ctx->fsr0_disp  = disp;
}

static void emit_load(Pic18EncCtx *ctx, MPReg dst, MPReg base, int16_t disp, uint8_t w) {
    /* Fast path: FSR1 (SP) or FSR2 (FP) with signed 8-bit disp uses INDF/PLUSW. */
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        uint16_t pw   = (base == PIC_SP) ? PIC_SFR_PLUSW1 : PIC_SFR_PLUSW2;
        uint16_t indf = (base == PIC_SP) ? PIC_SFR_INDF1  : PIC_SFR_INDF2;
        if (disp == 0) {
            if (w == 1u) {
                emit_movff(ctx, indf, rlo(dst));
            } else {
                emit16(ctx, pic18_movf(indf, PIC_W));
                emit16(ctx, pic18_movwf(rlo(dst)));
                emit16(ctx, pic18_movlw(1u));
                emit16(ctx, pic18_movf(pw, PIC_W));
                emit16(ctx, pic18_movwf(rhi(dst)));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
        emit16(ctx, pic18_movlw((uint8_t)(int8_t)disp));
        emit16(ctx, pic18_movf(pw, PIC_W));
        emit16(ctx, pic18_movwf(rlo(dst)));
        if (w >= 2u) {
            emit16(ctx, pic18_movlw((uint8_t)(int8_t)(disp + 1)));
            emit16(ctx, pic18_movf(pw, PIC_W));
            emit16(ctx, pic18_movwf(rhi(dst)));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    /* Fast path: if FSR0 already tracks `base`, use PLUSW0 for offsets in [-128..+126]. */
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            emit16(ctx, pic18_movlw((uint8_t)(int8_t)rel));
            emit16(ctx, pic18_movf(PIC_SFR_PLUSW0, PIC_W));
            emit16(ctx, pic18_movwf(rlo(dst)));
            if (w >= 2u) {
                emit16(ctx, pic18_movlw((uint8_t)(int8_t)(rel + 1)));
                emit16(ctx, pic18_movf(PIC_SFR_PLUSW0, PIC_W));
                emit16(ctx, pic18_movwf(rhi(dst)));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
    }
    emit_load_fsr0(ctx, base, disp);
    if (w == 1u) {
        emit_movff(ctx, PIC_SFR_INDF0, rlo(dst));
    } else {
        emit_movff(ctx, PIC_SFR_POSTINC0, rlo(dst));
        emit_movff(ctx, PIC_SFR_INDF0, rhi(dst));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
    fsr0_invalidate_reg(ctx, dst);
}

static void emit_store(Pic18EncCtx *ctx, MPReg src, MPReg base, int16_t disp, uint8_t w) {
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        uint16_t pw   = (base == PIC_SP) ? PIC_SFR_PLUSW1 : PIC_SFR_PLUSW2;
        uint16_t indf = (base == PIC_SP) ? PIC_SFR_INDF1  : PIC_SFR_INDF2;
        if (disp == 0) {
            emit_movff(ctx, rlo(src), indf);
            if (w >= 2u) {
                emit16(ctx, pic18_movlw(1u));
                emit_movff(ctx, rhi(src), pw);
            }
            return;
        }
        emit16(ctx, pic18_movlw((uint8_t)(int8_t)disp));
        emit_movff(ctx, rlo(src), pw);
        if (w >= 2u) {
            emit16(ctx, pic18_movlw((uint8_t)(int8_t)(disp + 1)));
            emit_movff(ctx, rhi(src), pw);
        }
        return;
    }
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            emit16(ctx, pic18_movlw((uint8_t)(int8_t)rel));
            emit_movff(ctx, rlo(src), PIC_SFR_PLUSW0);
            if (w >= 2u) {
                emit16(ctx, pic18_movlw((uint8_t)(int8_t)(rel + 1)));
                emit_movff(ctx, rhi(src), PIC_SFR_PLUSW0);
            }
            return;
        }
    }
    emit_load_fsr0(ctx, base, disp);
    if (w == 1u) {
        emit_movff(ctx, rlo(src), PIC_SFR_INDF0);
    } else {
        emit_movff(ctx, rlo(src), PIC_SFR_POSTINC0);
        emit_movff(ctx, rhi(src), PIC_SFR_INDF0);
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
}

/* PIC18 hardware 16x8->16 multiply using 1-TCY MULLW k. */
static void emit_mul_imm8(Pic18EncCtx *ctx, MPReg d, MPReg a, uint8_t k, uint8_t w) {
    if (w == 1u) {
        emit16(ctx, pic18_movf(rlo(a), PIC_W));
        emit16(ctx, pic18_mullw(k));
        emit_movff(ctx, PIC_SFR_PRODL, rlo(d));
        return;
    }
    bool alias  = (d == a);
    uint16_t tl = alias ? PIC_AT0 : rlo(d);
    uint16_t th = alias ? PIC_AT1 : rhi(d);
    emit16(ctx, pic18_movf(rlo(a), PIC_W));
    emit16(ctx, pic18_mullw(k));
    emit_movff(ctx, PIC_SFR_PRODL, tl);
    emit_movff(ctx, PIC_SFR_PRODH, th);
    emit16(ctx, pic18_movf(rhi(a), PIC_W));
    emit16(ctx, pic18_mullw(k));
    emit16(ctx, pic18_movf(PIC_SFR_PRODL, PIC_W));
    emit16(ctx, pic18_addwf(th, PIC_F));
    if (alias) {
        emit_movff(ctx, PIC_AT0, rlo(d));
        emit_movff(ctx, PIC_AT1, rhi(d));
    }
}

/* PIC18 hardware 16x16->16 multiply (3 single-cycle MULWF). */
static void emit_mul(Pic18EncCtx *ctx, MPReg d, MPReg a, MPReg b, uint8_t w) {
    if (w == 1u) {
        emit16(ctx, pic18_movf(rlo(a), PIC_W));
        emit16(ctx, pic18_mulwf(rlo(b)));
        emit_movff(ctx, PIC_SFR_PRODL, rlo(d));
        return;
    }
    bool alias  = (d == a || d == b);
    uint16_t tl = alias ? PIC_AT0 : rlo(d);
    uint16_t th = alias ? PIC_AT1 : rhi(d);
    /* MOVFF does NOT clobber WREG, so aL stays in WREG for MULWF bH. */
    emit16(ctx, pic18_movf(rlo(a), PIC_W));
    emit16(ctx, pic18_mulwf(rlo(b)));
    emit_movff(ctx, PIC_SFR_PRODL, tl);
    emit_movff(ctx, PIC_SFR_PRODH, th);
    emit16(ctx, pic18_mulwf(rhi(b)));
    emit16(ctx, pic18_movf(PIC_SFR_PRODL, PIC_W));
    emit16(ctx, pic18_addwf(th, PIC_F));
    emit16(ctx, pic18_movf(rhi(a), PIC_W));
    emit16(ctx, pic18_mulwf(rlo(b)));
    emit16(ctx, pic18_movf(PIC_SFR_PRODL, PIC_W));
    emit16(ctx, pic18_addwf(th, PIC_F));
    if (alias) {
        emit_movff(ctx, PIC_AT0, rlo(d));
        emit_movff(ctx, PIC_AT1, rhi(d));
    }
}

/* PIC18 hardware 16x16->32 multiply directly into rlo_r/rhi_r when disjoint. */
static void emit_mul_wide(Pic18EncCtx *ctx, MPReg rlo_r, MPReg rhi_r,
                          MPReg a, MPReg b, bool is_signed) {
    bool direct = (rlo_r != a && rlo_r != b && rhi_r != a && rhi_r != b && rlo_r != rhi_r);
    uint16_t p0 = direct ? rlo(rlo_r) : PIC_AT0;
    uint16_t p1 = direct ? rhi(rlo_r) : PIC_AT1;
    uint16_t p2 = direct ? rlo(rhi_r) : PIC_AT2;
    uint16_t p3 = direct ? rhi(rhi_r) : PIC_AT3;

    /* 1. aL * bL -> p1:p0 */
    emit16(ctx, pic18_movf(rlo(a), PIC_W));
    emit16(ctx, pic18_mulwf(rlo(b)));
    emit_movff(ctx, PIC_SFR_PRODL, p0);
    emit_movff(ctx, PIC_SFR_PRODH, p1);
    /* 2. aH * bH -> p3:p2 */
    emit16(ctx, pic18_movf(rhi(a), PIC_W));
    emit16(ctx, pic18_mulwf(rhi(b)));
    emit_movff(ctx, PIC_SFR_PRODL, p2);
    emit_movff(ctx, PIC_SFR_PRODH, p3);
    /* 3. aH * bL -> add to p3:p2:p1 (WREG still holds aH) */
    emit16(ctx, pic18_mulwf(rlo(b)));
    emit16(ctx, pic18_movf(PIC_SFR_PRODL, PIC_W));
    emit16(ctx, pic18_addwf(p1, PIC_F));
    emit16(ctx, pic18_movf(PIC_SFR_PRODH, PIC_W));
    emit16(ctx, pic18_addwfc(p2, PIC_F));
    emit16(ctx, pic18_btfsc(PIC_SFR_STATUS, 0u));
    emit16(ctx, pic18_incf(p3, PIC_F));
    /* 4. aL * bH -> add to p3:p2:p1 */
    emit16(ctx, pic18_movf(rlo(a), PIC_W));
    emit16(ctx, pic18_mulwf(rhi(b)));
    emit16(ctx, pic18_movf(PIC_SFR_PRODL, PIC_W));
    emit16(ctx, pic18_addwf(p1, PIC_F));
    emit16(ctx, pic18_movf(PIC_SFR_PRODH, PIC_W));
    emit16(ctx, pic18_addwfc(p2, PIC_F));
    emit16(ctx, pic18_btfsc(PIC_SFR_STATUS, 0u));
    emit16(ctx, pic18_incf(p3, PIC_F));

    if (is_signed) {
        emit16(ctx, pic18_btfss(rhi(a), 7u));
        uint64_t s1_pos = cur_pos(ctx);
        emit16(ctx, pic18_bra(0));
        emit16(ctx, pic18_movf(rlo(b), PIC_W));
        emit16(ctx, pic18_subwf(p2, PIC_F));
        emit16(ctx, pic18_movf(rhi(b), PIC_W));
        emit16(ctx, pic18_subwfb(p3, PIC_F));
        if (!patch_bra(ctx, s1_pos, cur_pos(ctx))) ctx->encode_err = true;

        emit16(ctx, pic18_btfss(rhi(b), 7u));
        uint64_t s2_pos = cur_pos(ctx);
        emit16(ctx, pic18_bra(0));
        emit16(ctx, pic18_movf(rlo(a), PIC_W));
        emit16(ctx, pic18_subwf(p2, PIC_F));
        emit16(ctx, pic18_movf(rhi(a), PIC_W));
        emit16(ctx, pic18_subwfb(p3, PIC_F));
        if (!patch_bra(ctx, s2_pos, cur_pos(ctx))) ctx->encode_err = true;
    }
    if (!direct) {
        emit_movff(ctx, PIC_AT0, rlo(rlo_r));
        emit_movff(ctx, PIC_AT1, rhi(rlo_r));
        emit_movff(ctx, PIC_AT2, rlo(rhi_r));
        emit_movff(ctx, PIC_AT3, rhi(rhi_r));
    }
}

static void emit_cond_jump(Pic18EncCtx *ctx, uint16_t br_if_true, uint16_t br_if_false,
                           Pic18BrTarget *tgt, bool short_br, bool use_bra) {
    if (short_br) {
        emit_tgt_bcc(ctx, br_if_true, tgt);
    } else {
        uint64_t sk_pos = cur_pos(ctx);
        emit16(ctx, pic18_bcc(br_if_false, 0));
        emit_tgt_jmp(ctx, tgt, use_bra);
        if (!patch_bcc(ctx, sk_pos, br_if_false, cur_pos(ctx))) ctx->encode_err = true;
    }
}

/* Emit branch to `tgt` if `lhs <cc> rhs_op` (width = 1 or 2). */
static void emit_br_cmp(Pic18EncCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                        MCond cc, uint8_t w, Pic18BrTarget *tgt,
                        bool short_br, bool use_bra) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = is_imm ? (uint16_t)rhs_op->u.imm : 0u;
    MPReg rhs    = is_imm ? PIC_R0 : rhs_op->u.preg;
    if (w == 1u) imm &= 0xFFu;

    /* Transform GT/LE/HI/LS into LT/GE/CC/CS. */
    if (is_imm) {
        uint16_t smax = (w == 1u) ? 0x7Fu : 0x7FFFu;
        uint16_t umax = (w == 1u) ? 0xFFu : 0xFFFFu;
        if (cc == MCOND_GT) {
            if (imm == smax) return; /* always false */
            imm = (uint16_t)(imm + 1u);
            cc  = MCOND_GE;
        } else if (cc == MCOND_LE) {
            if (imm == smax) { emit_tgt_jmp(ctx, tgt, use_bra); return; }
            imm = (uint16_t)(imm + 1u);
            cc  = MCOND_LT;
        } else if (cc == MCOND_HI) {
            if (imm == umax) return;
            imm = (uint16_t)(imm + 1u);
            cc  = MCOND_CS;
        } else if (cc == MCOND_LS) {
            if (imm == umax) { emit_tgt_jmp(ctx, tgt, use_bra); return; }
            imm = (uint16_t)(imm + 1u);
            cc  = MCOND_CC;
        } else if (cc == MCOND_CC && imm == 0u) {
            return;
        } else if (cc == MCOND_CS && imm == 0u) {
            emit_tgt_jmp(ctx, tgt, use_bra);
            return;
        } else if (cc == MCOND_LT && imm == (w == 1u ? 0x80u : 0x8000u)) {
            return;
        } else if (cc == MCOND_GE && imm == (w == 1u ? 0x80u : 0x8000u)) {
            emit_tgt_jmp(ctx, tgt, use_bra);
            return;
        }
        if (w == 1u) imm &= 0xFFu;
    } else {
        if (cc == MCOND_GT)      { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_LT; }
        else if (cc == MCOND_LE) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_GE; }
        else if (cc == MCOND_HI) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CC; }
        else if (cc == MCOND_LS) { MPReg t = lhs; lhs = rhs; rhs = t; cc = MCOND_CS; }
    }

    /* Fast sign-bit check for signed compare against 0. */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        uint16_t msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        emit16(ctx, (cc == MCOND_LT) ? pic18_btfsc(msb, 7u) : pic18_btfss(msb, 7u));
        emit_tgt_jmp(ctx, tgt, use_bra);
        return;
    }

    /* Fast zero checks for EQ / NE. */
    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) {
            emit16(ctx, pic18_movf(rlo(lhs), PIC_F));
        } else {
            emit16(ctx, pic18_movf(rlo(lhs), PIC_W));
            emit16(ctx, pic18_iorwf(rhi(lhs), PIC_W));
        }
        emit_cond_jump(ctx,
                       (cc == MCOND_EQ) ? PIC18_BZ  : PIC18_BNZ,
                       (cc == MCOND_EQ) ? PIC18_BNZ : PIC18_BZ,
                       tgt, short_br, use_bra);
        return;
    }

    /* General EQ / NE. */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
            else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
            emit16(ctx, pic18_xorwf(rlo(lhs), PIC_W));
            emit_cond_jump(ctx,
                           (cc == MCOND_EQ) ? PIC18_BZ  : PIC18_BNZ,
                           (cc == MCOND_EQ) ? PIC18_BNZ : PIC18_BZ,
                           tgt, short_br, use_bra);
            return;
        }
        if (cc == MCOND_EQ) {
            if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
            else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
            emit16(ctx, pic18_cpfseq(rlo(lhs)));
            uint64_t sk1 = cur_pos(ctx);
            emit16(ctx, pic18_bra(0));
            if (is_imm) emit16(ctx, pic18_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
            else        emit16(ctx, pic18_movf(rhi(rhs), PIC_W));
            emit16(ctx, pic18_cpfseq(rhi(lhs)));
            uint64_t sk2 = cur_pos(ctx);
            emit16(ctx, pic18_bra(0));
            emit_tgt_jmp(ctx, tgt, use_bra);
            uint64_t end = cur_pos(ctx);
            if (!patch_bra(ctx, sk1, end) || !patch_bra(ctx, sk2, end)) {
                ctx->encode_err = true;
            }
        } else {
            if (use_bra) {
                if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
                else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
                emit16(ctx, pic18_cpfseq(rlo(lhs)));
                emit_tgt_bra(ctx, tgt);
                if (is_imm) emit16(ctx, pic18_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
                else        emit16(ctx, pic18_movf(rhi(rhs), PIC_W));
                emit16(ctx, pic18_cpfseq(rhi(lhs)));
                emit_tgt_bra(ctx, tgt);
            } else {
                if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
                else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
                emit16(ctx, pic18_cpfseq(rlo(lhs)));
                uint64_t hit1 = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                if (is_imm) emit16(ctx, pic18_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
                else        emit16(ctx, pic18_movf(rhi(rhs), PIC_W));
                emit16(ctx, pic18_cpfseq(rhi(lhs)));
                uint64_t hit2 = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                uint64_t sk = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                uint64_t hit_pos = cur_pos(ctx);
                emit_tgt_goto(ctx, tgt);
                uint64_t end = cur_pos(ctx);
                if (!patch_bra(ctx, hit1, hit_pos) || !patch_bra(ctx, hit2, hit_pos) ||
                    !patch_bra(ctx, sk, end)) {
                    ctx->encode_err = true;
                }
            }
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u) and Signed LT (<s) / GE (>=s): compute lhs - rhs. */
    if (w == 1u) {
        if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
        else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
        emit16(ctx, pic18_subwf(rlo(lhs), PIC_W));
    } else {
        if (is_imm) emit16(ctx, pic18_movlw((uint8_t)(imm & 0xFFu)));
        else        emit16(ctx, pic18_movf(rlo(rhs), PIC_W));
        emit16(ctx, pic18_subwf(rlo(lhs), PIC_W));
        if (is_imm) emit16(ctx, pic18_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
        else        emit16(ctx, pic18_movf(rhi(rhs), PIC_W));
        emit16(ctx, pic18_subwfb(rhi(lhs), PIC_W));
    }

    if (cc == MCOND_CC) {
        emit_cond_jump(ctx, PIC18_BNC, PIC18_BC, tgt, short_br, use_bra);
    } else if (cc == MCOND_CS) {
        emit_cond_jump(ctx, PIC18_BC, PIC18_BNC, tgt, short_br, use_bra);
    } else {
        /* Signed: STATUS.N ^ STATUS.OV (W holds high-byte result; flipping bit 7 sets N). */
        emit16(ctx, pic18_btfsc(PIC_SFR_STATUS, 3u));
        emit16(ctx, pic18_xorlw(128u));
        if (cc == MCOND_LT) {
            emit_cond_jump(ctx, PIC18_BN, PIC18_BNN, tgt, short_br, use_bra);
        } else {
            emit_cond_jump(ctx, PIC18_BNN, PIC18_BN, tgt, short_br, use_bra);
        }
    }
}

static void emit_shli(Pic18EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh == 4u) {
            emit16(ctx, pic18_swapf(rlo(s), PIC_W));
            emit16(ctx, pic18_andlw(240u));
            emit16(ctx, pic18_movwf(rlo(d)));
            return;
        }
        if (sh >= 4u) {
            emit16(ctx, pic18_swapf(rlo(s), PIC_W));
            emit16(ctx, pic18_andlw(240u));
            emit16(ctx, pic18_movwf(rlo(d)));
            for (uint32_t i = 4u; i < sh; ++i) {
                emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
                emit16(ctx, pic18_rlcf(rlo(d), PIC_F));
            }
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rlcf(rlo(d), PIC_F));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit16(ctx, pic18_swapf(rlo(s), PIC_W));
        emit16(ctx, pic18_andlw(240u));
        emit16(ctx, pic18_movwf(rhi(d)));
        emit16(ctx, pic18_clrf(rlo(d)));
        for (uint32_t i = 12u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rlcf(rhi(d), PIC_F));
        }
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rlo(s), rhi(d));
        emit16(ctx, pic18_clrf(rlo(d)));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rlcf(rhi(d), PIC_F));
        }
        return;
    }
    if (sh == 7u) {
        emit16(ctx, pic18_rrcf(rhi(s), PIC_W));
        emit_movff(ctx, rlo(s), rhi(d));
        emit16(ctx, pic18_clrf(rlo(d)));
        emit16(ctx, pic18_rrcf(rhi(d), PIC_F));
        emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
        emit16(ctx, pic18_rlcf(rlo(d), PIC_F));
        emit16(ctx, pic18_rlcf(rhi(d), PIC_F));
    }
}

static void emit_shri(Pic18EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh >= 4u) {
            emit16(ctx, pic18_swapf(rlo(s), PIC_W));
            emit16(ctx, pic18_andlw(15u));
            emit16(ctx, pic18_movwf(rlo(d)));
            for (uint32_t i = 4u; i < sh; ++i) {
                emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
                emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
            }
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit16(ctx, pic18_swapf(rhi(s), PIC_W));
        emit16(ctx, pic18_andlw(15u));
        emit16(ctx, pic18_movwf(rlo(d)));
        emit16(ctx, pic18_clrf(rhi(d)));
        for (uint32_t i = 12u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        }
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rhi(s), rlo(d));
        emit16(ctx, pic18_clrf(rhi(d)));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        }
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
        emit16(ctx, pic18_rrcf(rhi(d), PIC_F));
        emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
    }
}

static void emit_sari(Pic18EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit16(ctx, pic18_rlcf(rlo(d), PIC_W));
            emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh == 15u) {
        emit16(ctx, pic18_clrf(rlo(d)));
        emit16(ctx, pic18_btfsc(rhi(s), 7u));
        emit16(ctx, pic18_setf(rlo(d)));
        emit_movff(ctx, rlo(d), rhi(d));
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rhi(s), rlo(d));
        emit16(ctx, pic18_clrf(rhi(d)));
        emit16(ctx, pic18_btfsc(rlo(d), 7u));
        emit16(ctx, pic18_setf(rhi(d)));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit16(ctx, pic18_rlcf(rlo(d), PIC_W));
            emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
        }
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit16(ctx, pic18_rlcf(rhi(d), PIC_W));
        emit16(ctx, pic18_rrcf(rhi(d), PIC_F));
        emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
    }
}

static void emit_var_shift(Pic18EncCtx *ctx, MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint8_t mask = (w == 1u) ? 7u : 15u;
    emit16(ctx, pic18_movf(rlo(cnt), PIC_W));
    emit16(ctx, pic18_andlw(mask));
    emit16(ctx, pic18_movwf(PIC_AT0));
    emit_mov_pair(ctx, d, a, w);

    /* Byte-shift fast path for cnt >= 8. */
    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        emit16(ctx, pic18_btfss(PIC_AT0, 3u));
        uint64_t no8_pos = cur_pos(ctx);
        emit16(ctx, pic18_bra(0));
        if (op == MI_AVR_SHL) {
            emit_movff(ctx, rlo(d), rhi(d));
            emit16(ctx, pic18_clrf(rlo(d)));
        } else {
            emit_movff(ctx, rhi(d), rlo(d));
            emit16(ctx, pic18_clrf(rhi(d)));
        }
        emit16(ctx, pic18_bcf(PIC_AT0, 3u));
        if (!patch_bra(ctx, no8_pos, cur_pos(ctx))) ctx->encode_err = true;
    }

    emit16(ctx, pic18_movf(PIC_AT0, PIC_F));
    uint64_t done_br = cur_pos(ctx);
    emit16(ctx, pic18_bcc(PIC18_BZ, 0));

    uint64_t loop_pos = cur_pos(ctx);
    if (op == MI_AVR_SHL) {
        emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
        emit16(ctx, pic18_rlcf(rlo(d), PIC_F));
        if (w >= 2u) emit16(ctx, pic18_rlcf(rhi(d), PIC_F));
    } else if (op == MI_AVR_SHR) {
        emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
        if (w >= 2u) emit16(ctx, pic18_rrcf(rhi(d), PIC_F));
        emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
    } else {
        uint16_t top = (w == 1u) ? rlo(d) : rhi(d);
        emit16(ctx, pic18_rlcf(top, PIC_W));
        if (w >= 2u) emit16(ctx, pic18_rrcf(rhi(d), PIC_F));
        emit16(ctx, pic18_rrcf(rlo(d), PIC_F));
    }
    emit16(ctx, pic18_decfsz(PIC_AT0, PIC_F));
    uint64_t back_pos = cur_pos(ctx);
    emit16(ctx, pic18_bra(0));
    if (!patch_bra(ctx, back_pos, loop_pos)) ctx->encode_err = true;
    if (!patch_bcc(ctx, done_br, PIC18_BZ, cur_pos(ctx))) ctx->encode_err = true;
}

/* =========================================================================
 * MIR Instruction Encoder
 * ========================================================================= */

static void encode_inst(Pic18EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    uint8_t w = (ins->width == 1u) ? 1u : 2u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI:
            emit_li_pair(ctx, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm, w);
            return;

        case MI_AVR_MOV:
        case MI_COPY:
            emit_mov_pair(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, w);
            return;

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const MOperand *sym = &ins->ops[1];
            int64_t off = sym->u.sym.offset;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, sym->u.sym.name, false);
            emit_movlw_reloc(ctx, sym_idx, R_PIC18_LO8, off);
            emit16(ctx, pic18_movwf(rlo(d)));
            emit_movlw_reloc(ctx, sym_idx, R_PIC18_HI8, off);
            emit16(ctx, pic18_movwf(rhi(d)));
            return;
        }

        case MI_AVR_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_ST:
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            emit16(ctx, pic18_movf(PIC_SFR_POSTDEC1, PIC_W));
            emit_movff(ctx, rhi(r), PIC_SFR_POSTDEC1);
            emit_movff(ctx, rlo(r), PIC_SFR_INDF1);
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            emit_movff(ctx, PIC_SFR_POSTINC1, rlo(r));
            emit_movff(ctx, PIC_SFR_POSTINC1, rhi(r));
            return;
        }

        case MI_AVR_IN_SP:
            emit_mov_pair(ctx, ins->ops[0].u.preg, PIC_SP, 2u);
            return;

        case MI_AVR_OUT_SP:
            emit_mov_pair(ctx, PIC_SP, ins->ops[0].u.preg, 2u);
            return;

        case MI_AVR_ADJ_SP:
            emit_addi(ctx, PIC_SP, PIC_SP, (uint16_t)ins->ops[0].u.imm, 2u);
            return;

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_addwf(rlo(d), PIC_F));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_addwfc(rhi(d), PIC_F));
                }
            } else if (d == b) {
                emit16(ctx, pic18_movf(rlo(a), PIC_W));
                emit16(ctx, pic18_addwf(rlo(d), PIC_F));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(a), PIC_W));
                    emit16(ctx, pic18_addwfc(rhi(d), PIC_F));
                }
            } else {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_addwf(rlo(a), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_addwfc(rhi(a), PIC_W));
                    emit16(ctx, pic18_movwf(rhi(d)));
                }
            }
            return;
        }

        case MI_AVR_ADDI:
            emit_addi(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_subwf(rlo(d), PIC_F));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_subwfb(rhi(d), PIC_F));
                }
            } else {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_subwf(rlo(a), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_subwfb(rhi(a), PIC_W));
                    emit16(ctx, pic18_movwf(rhi(d)));
                }
            }
            return;
        }

        case MI_AVR_MUL:
            if (ins->ops[2].kind == MOP_IMM) {
                emit_mul_imm8(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                              (uint8_t)ins->ops[2].u.imm, w);
            } else {
                emit_mul(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, w);
            }
            return;

        case MI_AVR_MUL_WIDE:
            emit_mul_wide(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                          ins->ops[2].u.preg, ins->ops[3].u.preg, ins->is_signed);
            return;

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint16_t base = (ins->op == MI_AVR_AND) ? 0x1400u
                          : (ins->op == MI_AVR_OR)  ? 0x1000u : 0x1800u;
            if (d == a) {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_fda(base, rlo(d), PIC_F));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_fda(base, rhi(d), PIC_F));
                }
            } else if (d == b) {
                emit16(ctx, pic18_movf(rlo(a), PIC_W));
                emit16(ctx, pic18_fda(base, rlo(d), PIC_F));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(a), PIC_W));
                    emit16(ctx, pic18_fda(base, rhi(d), PIC_F));
                }
            } else {
                emit16(ctx, pic18_movf(rlo(b), PIC_W));
                emit16(ctx, pic18_fda(base, rlo(a), PIC_W));
                emit16(ctx, pic18_movwf(rlo(d)));
                if (w >= 2u) {
                    emit16(ctx, pic18_movf(rhi(b), PIC_W));
                    emit16(ctx, pic18_fda(base, rhi(a), PIC_W));
                    emit16(ctx, pic18_movwf(rhi(d)));
                }
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t k = (uint16_t)ins->ops[2].u.imm;
            uint8_t lo = (uint8_t)(k & 0xFFu);
            uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
            uint16_t base = (ins->op == MI_AVR_ANDI) ? 0x1400u
                          : (ins->op == MI_AVR_ORI)  ? 0x1000u : 0x1800u;
            /* Low byte */
            if (ins->op == MI_AVR_ANDI && lo == 0u) {
                emit16(ctx, pic18_clrf(rlo(d)));
            } else if ((ins->op == MI_AVR_ANDI && lo == 0xFFu) ||
                       (ins->op == MI_AVR_ORI  && lo == 0u) ||
                       (ins->op == MI_AVR_XORI && lo == 0u)) {
                if (d != s) emit_movff(ctx, rlo(s), rlo(d));
            } else if (ins->op == MI_AVR_ORI && lo == 0xFFu) {
                emit16(ctx, pic18_setf(rlo(d)));
            } else if (ins->op == MI_AVR_XORI && lo == 0xFFu) {
                if (d == s) {
                    emit16(ctx, pic18_comf(rlo(d), PIC_F));
                } else {
                    emit16(ctx, pic18_comf(rlo(s), PIC_W));
                    emit16(ctx, pic18_movwf(rlo(d)));
                }
            } else {
                emit16(ctx, pic18_movlw(lo));
                if (d == s) {
                    emit16(ctx, pic18_fda(base, rlo(d), PIC_F));
                } else {
                    emit16(ctx, pic18_fda(base, rlo(s), PIC_W));
                    emit16(ctx, pic18_movwf(rlo(d)));
                }
            }
            if (w >= 2u) {
                if (ins->op == MI_AVR_ANDI && hi == 0u) {
                    emit16(ctx, pic18_clrf(rhi(d)));
                } else if ((ins->op == MI_AVR_ANDI && hi == 0xFFu) ||
                           (ins->op == MI_AVR_ORI  && hi == 0u) ||
                           (ins->op == MI_AVR_XORI && hi == 0u)) {
                    if (d != s) emit_movff(ctx, rhi(s), rhi(d));
                } else if (ins->op == MI_AVR_ORI && hi == 0xFFu) {
                    emit16(ctx, pic18_setf(rhi(d)));
                } else if (ins->op == MI_AVR_XORI && hi == 0xFFu) {
                    if (d == s) {
                        emit16(ctx, pic18_comf(rhi(d), PIC_F));
                    } else {
                        emit16(ctx, pic18_comf(rhi(s), PIC_W));
                        emit16(ctx, pic18_movwf(rhi(d)));
                    }
                } else {
                    emit16(ctx, pic18_movlw(hi));
                    if (d == s) {
                        emit16(ctx, pic18_fda(base, rhi(d), PIC_F));
                    } else {
                        emit16(ctx, pic18_fda(base, rhi(s), PIC_W));
                        emit16(ctx, pic18_movwf(rhi(d)));
                    }
                }
            }
            return;
        }

        case MI_AVR_SHLI:
            emit_shli(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHRI:
            emit_shri(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SARI:
            emit_sari(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
            emit_var_shift(ctx, ins->op,
                           ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, w);
            return;

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_movff(ctx, rlo(s), rlo(d));
            emit16(ctx, pic18_clrf(rhi(d)));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_movff(ctx, rlo(s), rlo(d));
            emit16(ctx, pic18_clrf(rhi(d)));
            emit16(ctx, pic18_btfsc(rlo(d), 7u));
            emit16(ctx, pic18_setf(rhi(d)));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MCond cc  = ins->ops[3].u.cond;
            bool rhs_is_imm = (ins->ops[2].kind == MOP_IMM);
            bool disjoint   = (d != lhs) && (rhs_is_imm || d != ins->ops[2].u.preg);
            if (disjoint) {
                Pic18BrTarget e_tgt = br_target_inline();
                emit16(ctx, pic18_clrf(rlo(d)));
                emit16(ctx, pic18_clrf(rhi(d)));
                emit_br_cmp(ctx, lhs, &ins->ops[2], pic18_invert_cond(cc), w, &e_tgt, true, true);
                emit16(ctx, pic18_incf(rlo(d), PIC_F));
                bind_inline_target(ctx, &e_tgt);
            } else {
                Pic18BrTarget t_tgt = br_target_inline();
                emit_br_cmp(ctx, lhs, &ins->ops[2], cc, w, &t_tgt, true, true);
                emit16(ctx, pic18_clrf(rlo(d)));
                emit16(ctx, pic18_clrf(rhi(d)));
                uint64_t e_br = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                bind_inline_target(ctx, &t_tgt);
                emit16(ctx, pic18_movlw(1u));
                emit16(ctx, pic18_movwf(rlo(d)));
                emit16(ctx, pic18_clrf(rhi(d)));
                if (!patch_bra(ctx, e_br, cur_pos(ctx))) ctx->encode_err = true;
            }
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            if (tv == fv) {
                emit_mov_pair(ctx, d, tv, w);
                return;
            }
            if (d == fv) {
                emit16(ctx, pic18_movf(rlo(cond), PIC_F));
                uint64_t br = cur_pos(ctx);
                emit16(ctx, pic18_bcc(PIC18_BZ, 0));
                emit_mov_pair(ctx, d, tv, w);
                if (!patch_bcc(ctx, br, PIC18_BZ, cur_pos(ctx))) ctx->encode_err = true;
                return;
            }
            if (d == tv) {
                emit16(ctx, pic18_movf(rlo(cond), PIC_F));
                uint64_t br = cur_pos(ctx);
                emit16(ctx, pic18_bcc(PIC18_BNZ, 0));
                emit_mov_pair(ctx, d, fv, w);
                if (!patch_bcc(ctx, br, PIC18_BNZ, cur_pos(ctx))) ctx->encode_err = true;
                return;
            }
            emit16(ctx, pic18_movf(rlo(cond), PIC_F));
            uint64_t f_br = cur_pos(ctx);
            emit16(ctx, pic18_bcc(PIC18_BZ, 0));
            emit_mov_pair(ctx, d, tv, w);
            uint64_t e_br = cur_pos(ctx);
            emit16(ctx, pic18_bra(0));
            if (!patch_bcc(ctx, f_br, PIC18_BZ, cur_pos(ctx))) ctx->encode_err = true;
            emit_mov_pair(ctx, d, fv, w);
            if (!patch_bra(ctx, e_br, cur_pos(ctx))) ctx->encode_err = true;
            return;
        }

        case MI_AVR_ATOMIC_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            return;

        case MI_AVR_ATOMIC_ST:
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            return;

        case MI_AVR_ATOMIC_RMW: {
            fsr0_invalidate_all(ctx);
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            /* Load old value into AT0:AT1. */
            emit_load_fsr0(ctx, ptr, 0);
            if (w == 1u) {
                emit_movff(ctx, PIC_SFR_INDF0, PIC_AT0);
            } else {
                emit_movff(ctx, PIC_SFR_POSTINC0, PIC_AT0);
                emit_movff(ctx, PIC_SFR_INDF0, PIC_AT1);
            }
            /* Compute new value in AT2:AT3. */
            switch ((unsigned)rop) {
                case PIR_RMW_XCHG:
                    emit_movff(ctx, rlo(val), PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, rhi(val), PIC_AT3);
                    break;
                case PIR_RMW_ADD:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_addwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_addwfc(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                    }
                    break;
                case PIR_RMW_SUB:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_subwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_subwfb(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                    }
                    break;
                case PIR_RMW_AND:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_andwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_andwf(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                    }
                    break;
                case PIR_RMW_OR:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_iorwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_iorwf(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                    }
                    break;
                case PIR_RMW_XOR:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_xorwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_xorwf(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                    }
                    break;
                case PIR_RMW_NAND:
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_andwf(PIC_AT0, PIC_W));
                    emit16(ctx, pic18_movwf(PIC_AT2));
                    emit16(ctx, pic18_comf(PIC_AT2, PIC_F));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_andwf(PIC_AT1, PIC_W));
                        emit16(ctx, pic18_movwf(PIC_AT3));
                        emit16(ctx, pic18_comf(PIC_AT3, PIC_F));
                    }
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    bool is_s   = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                    bool is_min = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                    emit16(ctx, pic18_movf(rlo(val), PIC_W));
                    emit16(ctx, pic18_subwf(PIC_AT0, PIC_W));
                    if (w >= 2u) {
                        emit16(ctx, pic18_movf(rhi(val), PIC_W));
                        emit16(ctx, pic18_subwfb(PIC_AT1, PIC_W));
                    }
                    uint16_t bcc_op;
                    if (is_s) {
                        emit16(ctx, pic18_btfsc(PIC_SFR_STATUS, 3u));
                        emit16(ctx, pic18_xorlw(128u));
                        bcc_op = is_min ? PIC18_BNN : PIC18_BN;
                    } else {
                        bcc_op = is_min ? PIC18_BC : PIC18_BNC;
                    }
                    uint64_t take_br = cur_pos(ctx);
                    emit16(ctx, pic18_bcc(bcc_op, 0));
                    emit_movff(ctx, PIC_AT0, PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, PIC_AT1, PIC_AT3);
                    uint64_t done_br = cur_pos(ctx);
                    emit16(ctx, pic18_bra(0));
                    if (!patch_bcc(ctx, take_br, bcc_op, cur_pos(ctx))) ctx->encode_err = true;
                    emit_movff(ctx, rlo(val), PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, rhi(val), PIC_AT3);
                    if (!patch_bra(ctx, done_br, cur_pos(ctx))) ctx->encode_err = true;
                    break;
                }
                default:
                    ctx->encode_err = true;
                    break;
            }
            /* Store AT2:AT3 back to *ptr and return old AT0:AT1 in d. */
            fsr0_invalidate_all(ctx);
            emit_load_fsr0(ctx, ptr, 0);
            if (w == 1u) {
                emit_movff(ctx, PIC_AT2, PIC_SFR_INDF0);
                emit_movff(ctx, PIC_AT0, rlo(d));
            } else {
                emit_movff(ctx, PIC_AT2, PIC_SFR_POSTINC0);
                emit_movff(ctx, PIC_AT3, PIC_SFR_INDF0);
                emit_movff(ctx, PIC_AT0, rlo(d));
                emit_movff(ctx, PIC_AT1, rhi(d));
            }
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            fsr0_invalidate_all(ctx);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            emit_load_fsr0(ctx, ptr, 0);
            uint64_t neq1 = 0u, neq2 = 0u;
            bool has_neq2 = false;
            if (w == 1u) {
                emit_movff(ctx, PIC_SFR_INDF0, rlo(d_old));
                emit16(ctx, pic18_clrf(rhi(d_old)));
                emit16(ctx, pic18_movf(rlo(exp), PIC_W));
                emit16(ctx, pic18_cpfseq(rlo(d_old)));
                neq1 = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                emit_movff(ctx, rlo(des), PIC_SFR_INDF0);
            } else {
                emit_movff(ctx, PIC_SFR_POSTINC0, rlo(d_old));
                emit_movff(ctx, PIC_SFR_INDF0, rhi(d_old));
                emit16(ctx, pic18_movf(rlo(exp), PIC_W));
                emit16(ctx, pic18_cpfseq(rlo(d_old)));
                neq1 = cur_pos(ctx);
                emit16(ctx, pic18_bra(0));
                emit16(ctx, pic18_movf(rhi(exp), PIC_W));
                emit16(ctx, pic18_cpfseq(rhi(d_old)));
                neq2 = cur_pos(ctx);
                has_neq2 = true;
                emit16(ctx, pic18_bra(0));
                fsr0_invalidate_all(ctx);
                emit_load_fsr0(ctx, ptr, 0);
                emit_movff(ctx, rlo(des), PIC_SFR_POSTINC0);
                emit_movff(ctx, rhi(des), PIC_SFR_INDF0);
            }
            emit16(ctx, pic18_movlw(1u));
            emit16(ctx, pic18_movwf(rlo(d_ok)));
            emit16(ctx, pic18_clrf(rhi(d_ok)));
            uint64_t end_br = cur_pos(ctx);
            emit16(ctx, pic18_bra(0));

            uint64_t neq_pos = cur_pos(ctx);
            if (!patch_bra(ctx, neq1, neq_pos)) ctx->encode_err = true;
            if (has_neq2 && !patch_bra(ctx, neq2, neq_pos)) ctx->encode_err = true;
            emit16(ctx, pic18_clrf(rlo(d_ok)));
            emit16(ctx, pic18_clrf(rhi(d_ok)));
            if (!patch_bra(ctx, end_br, cur_pos(ctx))) ctx->encode_err = true;
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_JMP: {
            Pic18BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[0].u.block_id));
            emit_tgt_jmp(ctx, &tgt, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            Pic18BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[1].u.block_id));
            if (w == 1u) {
                emit16(ctx, pic18_movf(rlo(r), PIC_F));
            } else {
                emit16(ctx, pic18_movf(rlo(r), PIC_W));
                emit16(ctx, pic18_iorwf(rhi(r), PIC_W));
            }
            emit_cond_jump(ctx,
                           (ins->op == MI_AVR_BR_NZ) ? PIC18_BNZ : PIC18_BZ,
                           (ins->op == MI_AVR_BR_NZ) ? PIC18_BZ  : PIC18_BNZ,
                           &tgt, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            Pic18BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[3].u.block_id));
            emit_br_cmp(ctx, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond,
                        w, &tgt, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            emit_call_sym(ctx, sym, 0);
            return;
        }

        case MI_AVR_ICALL: {
            MPReg fn = ins->ops[0].u.preg;
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, "_pic18_icall", false);
            emit_movff(ctx, rlo(fn), PIC_AT0);
            emit_movff(ctx, rhi(fn), PIC_AT1);
            emit_call_sym(ctx, sym, 0);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx     = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            Pic18BrTarget def_tgt = br_target_blk(redir_blk(ctx, jt->default_blk));
            /* Bounds check: if idx >= num_entries (unsigned), goto default. */
            emit16(ctx, pic18_movlw((uint8_t)(jt->num_entries & 0xFFu)));
            emit16(ctx, pic18_subwf(rlo(idx), PIC_W));
            emit16(ctx, pic18_movlw((uint8_t)((jt->num_entries >> 8u) & 0xFFu)));
            emit16(ctx, pic18_subwfb(rhi(idx), PIC_W));
            uint64_t in_r = cur_pos(ctx);
            emit16(ctx, pic18_bcc(PIC18_BNC, 0));
            emit_tgt_goto(ctx, &def_tgt);
            if (!patch_bcc(ctx, in_r, PIC18_BNC, cur_pos(ctx))) ctx->encode_err = true;

            /* FSR0 = LJT + (idx << 1) */
            emit16(ctx, pic18_bcf(PIC_SFR_STATUS, 0u));
            emit16(ctx, pic18_rlcf(rlo(idx), PIC_W));
            emit16(ctx, pic18_movwf(PIC_AT0));
            emit16(ctx, pic18_rlcf(rhi(idx), PIC_W));
            emit16(ctx, pic18_movwf(PIC_AT1));

            uint32_t jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : 0u;
            emit_movlw_reloc(ctx, jt_sym, R_PIC18_LO8, 0);
            emit16(ctx, pic18_addwf(PIC_AT0, PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_FSR0L));
            emit_movlw_reloc(ctx, jt_sym, R_PIC18_HI8, 0);
            emit16(ctx, pic18_addwfc(PIC_AT1, PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_FSR0H));

            emit_movff(ctx, PIC_SFR_POSTINC0, PIC_AT0);
            emit_movff(ctx, PIC_SFR_INDF0, PIC_SFR_PCLATH);
            emit16(ctx, pic18_movf(PIC_AT0, PIC_W));
            emit16(ctx, pic18_movwf(PIC_SFR_PCL));
            return;
        }

        case MI_AVR_RET:
            emit16(ctx, pic18_return(0u));
            return;

        case MI_AVR_TRAP:
            emit16(ctx, pic18_reset());
            return;

        default:
            emit16(ctx, pic18_reset());
            ctx->encode_err = true;
            return;
    }
}

/* =========================================================================
 * Function & Module Object Emission
 * ========================================================================= */

static uint32_t pic18_est_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_COPY:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_POP:
        case MI_AVR_ZEXT8:
        case MI_AVR_SEXT8:       return 4u;
        case MI_AVR_PUSH:        return 5u;
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:      return 6u;
        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_LD:
        case MI_AVR_ST:
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 12u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 16u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
        case MI_AVR_SWITCH_TBL:  return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 26u;
        case MI_AVR_MUL:         return 32u;
        case MI_AVR_MUL_WIDE:
        case MI_AVR_ATOMIC_RMW:  return 48u;
        case MI_AVR_ATOMIC_CAS:  return 56u;
        default:                 return 16u;
    }
}

static PirObjSymBind pic18_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool pic18_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Pic18EncCtx *ctx = (Pic18EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool pic18_emit_blocks_pass(Pic18EncCtx *ctx, const MFunc *mf,
                                   const uint32_t *redir, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && redir[b] != b) continue;
        actual_blk_off[b] = cur_pos(ctx);
        fsr0_invalidate_all(ctx);

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_b = b + 1u;
        while (next_b < nb && redir[next_b] != next_b) next_b++;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            /* Elide fallthrough JMP to immediately following live block. */
            if (ins->op == MI_AVR_JMP && j + 1u == blk->insts.len &&
                next_b < nb && redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                continue;
            }
            /* Invert conditional branch over fallthrough JMP. */
            if (j + 2u == blk->insts.len && blk->insts.data[j + 1u].op == MI_AVR_JMP && next_b < nb) {
                uint32_t jmp_tgt = redir_blk(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (ins->op == MI_AVR_BR_CMP && redir_blk(ctx, ins->ops[3].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.ops[2].u.cond     = pic18_invert_cond(ins->ops[2].u.cond);
                    inv.ops[3].u.block_id = jmp_tgt;
                    encode_inst(ctx, mf, &inv);
                    fsr0_invalidate_all(ctx);
                    j++;
                    continue;
                }
                if ((ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) &&
                    redir_blk(ctx, ins->ops[1].u.block_id) == next_b) {
                    MInst inv = *ins;
                    inv.op                = (ins->op == MI_AVR_BR_NZ) ? MI_AVR_BR_Z : MI_AVR_BR_NZ;
                    inv.ops[1].u.block_id = jmp_tgt;
                    encode_inst(ctx, mf, &inv);
                    fsr0_invalidate_all(ctx);
                    j++;
                    continue;
                }
            }

            encode_inst(ctx, mf, ins);

            /* Maintain airtight FSR0 tracking: invalidate if ins modifies fsr0_base or FSR0. */
            if (ins->op == MI_AVR_CALL || ins->op == MI_AVR_ICALL || ins->op == MI_AVR_SWITCH_TBL ||
                ins->op == MI_AVR_JMP || ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z ||
                ins->op == MI_AVR_BR_CMP || ins->op == MI_AVR_RET || ins->op == MI_AVR_TRAP) {
                fsr0_invalidate_all(ctx);
            } else if (ins->op == MI_AVR_PUSH || ins->op == MI_AVR_POP ||
                       ins->op == MI_AVR_OUT_SP || ins->op == MI_AVR_ADJ_SP) {
                fsr0_invalidate_reg(ctx, PIC_SP);
                if (ins->op == MI_AVR_POP && ins->op_count >= 1u) {
                    fsr0_invalidate_reg(ctx, ins->ops[0].u.preg);
                }
            } else if (ins->op != MI_AVR_LD && ins->op != MI_AVR_ST &&
                       ins->op != MI_AVR_ATOMIC_LD && ins->op != MI_AVR_ATOMIC_ST) {
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        fsr0_invalidate_reg(ctx, ins->ops[k].u.preg);
                    }
                }
            }
        }
    }
    return !ctx->encode_err;
}

static bool pic18_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Pic18EncCtx *ctx      = (Pic18EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;

    /* Build empty-JMP block redirection table (matching pic18_asm.c). */
    uint32_t nb = mf->blocks.len;
    uint32_t *redir = nb ? (uint32_t *)malloc((size_t)nb * sizeof(uint32_t)) : NULL;
    if (nb && !redir) abort();
    for (uint32_t b = 0u; b < nb; ++b) redir[b] = b;
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        int32_t only = -1;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (only >= 0) { only = -2; break; }
            only = (int32_t)j;
        }
        if (only >= 0 && blk->insts.data[only].op == MI_AVR_JMP) {
            uint32_t dst = blk->insts.data[only].ops[0].u.block_id;
            if (dst < nb && dst != b) redir[b] = dst;
        }
    }
    uint32_t *vis = nb ? (uint32_t *)calloc((size_t)nb, sizeof(uint32_t)) : NULL;
    if (nb && !vis) abort();
    for (uint32_t b = 1u; b < nb; ++b) {
        uint32_t cur = b;
        while (redir[cur] != cur) {
            if (vis[cur] == b) { redir[cur] = cur; break; }
            if (vis[cur] != 0u) break;
            vis[cur] = b;
            cur = redir[cur];
        }
    }
    free(vis);
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t cur = redir[b];
        while (redir[cur] != cur) cur = redir[cur];
        redir[b] = cur;
    }
    ctx->blk_redir = redir;

    /* Pre-allocate .rodata jump tables (16-bit entries) before relaxation retries. */
    uint32_t  ro_sec  = UINT32_MAX;
    uint32_t *jt_syms = NULL;
    uint64_t *jt_offs = NULL;
    if (mf->jtables.len > 0u) {
        ro_sec  = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
        jt_syms = (uint32_t *)malloc((size_t)mf->jtables.len * sizeof(uint32_t));
        jt_offs = (uint64_t *)malloc((size_t)mf->jtables.len * sizeof(uint64_t));
        if (!jt_syms || !jt_offs) abort();
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            const MJTable *tab = &mf->jtables.data[jt];
            pir_obj_sec_align(ctx->obj, ro_sec, 2u);
            jt_offs[jt] = ctx->obj->secs[ro_sec].len;
            char jname[64];
            snprintf(jname, sizeof(jname), ".LJT%u_%u", mf->fn_index, jt);
            jt_syms[jt] = pir_obj_define_sym(ctx->obj, jname, true, ro_sec, jt_offs[jt],
                                             (uint64_t)tab->num_entries * 2u,
                                             PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < tab->num_entries; ++k) {
                pir_obj_emit_u16_le(ctx->obj, ro_sec, 0u);
            }
        }
    }
    ctx->jt_syms  = jt_syms;
    ctx->jt_count = mf->jtables.len;

    /* Estimate upper-bound emitted words to choose initial Bcc / BRA mode. */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && redir[b] != b) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic18_est_inst_words(&blk->insts.data[j]);
        }
    }
    uint32_t start_rlvl = (total_words <= 116u) ? 0u : (total_words <= 960u) ? 1u : 2u;

    /* Align function entry to 2 bytes (16-bit PIC18 word boundary). */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
    uint64_t fn_start         = cur_pos(ctx);
    uint32_t fn_sym           = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                   fn_start, 0u, pic18_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!actual_blk_off) abort();

    bool ok = false;
    for (uint32_t rlvl = start_rlvl; rlvl < 3u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len      = 0u;
        ctx->encode_err   = false;
        ctx->fsr0_valid   = false;
        ctx->use_short_br = (rlvl == 0u);
        ctx->use_bra      = (rlvl < 2u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        if (!pic18_emit_blocks_pass(ctx, mf, redir, actual_blk_off)) {
            ok = false;
            break;
        }

        /* Patch intra-function Bcc ([-128, +127]w) and BRA ([-1024, +1023]w); relax on overflow. */
        bool bcc_fail = false;
        bool bra_fail = false;
        bool need_anchor = (mf->jtables.len > 0u);
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const Pic18Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = actual_blk_off[fx->target_b];
            if (fx->kind == PIC18_FIX_BCC8_BLK) {
                if (!patch_bcc(ctx, fx->pos, fx->bcc_base, dst)) bcc_fail = true;
            } else if (fx->kind == PIC18_FIX_BRA11_BLK) {
                if (!patch_bra(ctx, fx->pos, dst)) bra_fail = true;
            } else if (fx->kind == PIC18_FIX_GOTO20_BLK) {
                need_anchor = true;
            }
        }
        if (bra_fail) {
            if (rlvl < 1u) rlvl = 1u; /* advance directly to rlvl == 2u */
            continue;
        }
        if (bcc_fail) {
            continue;
        }

        /* Emit R_PIC18_GOTO20 and jump-table PIR_REL_ABS16 relocations against .Lfn<idx>. */
        if (need_anchor) {
            char aname[64];
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t fn_base_sym = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                      fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const Pic18Fixup *fx = &ctx->fixups[fi];
                if (fx->kind != PIC18_FIX_GOTO20_BLK) continue;
                int64_t add = (int64_t)(actual_blk_off[fx->target_b] - fn_start);
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                      fn_base_sym, R_PIC18_GOTO20, add);
            }
            for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
                const MJTable *tab = &mf->jtables.data[jt];
                for (uint32_t k = 0u; k < tab->num_entries; ++k) {
                    uint32_t tb = redir[tab->targets[k]];
                    int64_t add = (int64_t)(actual_blk_off[tb] - fn_start);
                    pir_obj_add_reloc(ctx->obj, ro_sec, jt_offs[jt] + (uint64_t)k * 2u,
                                      fn_base_sym, PIR_REL_ABS16, add);
                }
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir = NULL;
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    free(actual_blk_off);
    free(jt_syms);
    free(jt_offs);
    free(redir);
    return ok;
}

static bool pic18_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                   const PirTargetSpec *target) {
    Pic18EncCtx *ctx = (Pic18EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool pic18_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Pic18EncCtx *ctx = (Pic18EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_pic18_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_pic18_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Pic18EncCtx *ctx = (Pic18EncCtx *)calloc(1u, sizeof(Pic18EncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = pic18_obj_emit_header;
    em->emit_function      = pic18_obj_emit_function;
    em->emit_globals       = pic18_obj_emit_globals;
    em->emit_module_footer = pic18_obj_emit_footer;
}

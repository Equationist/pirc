/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Microchip PIC16 Enhanced Mid-Range (PIC16F18855 / PIC16F1937, pic16-unknown-elf)
 * Direct ELF32 Little-Endian Machine-Code Binary Encoder.
 *
 * Consumes MIR produced by pir_pic_isel_func + pir_regalloc_run +
 * pir_pic_frame_lower and emits exact DS40001802 Table 36-3 14-bit PIC16F1xxx
 * machine-code instruction words (stored as 16-bit little-endian words, masked
 * to 0x3FFF) directly into PirObj (ELF32 LE, EM_MCHP_PIC = 204, e_flags = 16,
 * SHT_RELA).
 *
 * Register file (Bank 0 with BSR=0 + Unbanked Common RAM + Core SFRs — zero MOVLB!):
 *   Core SFRs (0x00..0x0B): INDF0, INDF1, PCL, STATUS(Z,DC,C), FSR0L/H, FSR1L/H, BSR, WREG, PCLATH
 *   Bank 0    (0x20..0x31): R0L/H..R7L/H (8 allocatable GP pairs), FPL/H (software FP)
 *   Common    (0x70..0x7F): T0L/H..T2L/H (3 caller-saved scratches), AT0..AT9 (emitter temps)
 *
 * Exploits PIC16F1xxx Enhanced Mid-Range 1-TCY instructions:
 *   MOVIW k[FSR1] / MOVWI k[FSR1] (k in -32..+31)
 *   MOVIW FSR0++  / MOVWI FSR0++  / MOVWI --FSR1 / MOVIW FSR1++
 *   ADDFSR n, k   (k in -32..+31)
 *   LSLF / LSRF / ASRF / ADDWFC / SUBWFB / CALLW / BRW / BRA / MOVLP
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * PIC16 ELF32 Relocation Types (SHT_RELA, EM_MCHP_PIC = 204, e_flags = 16)
 *
 *   PIR_REL_ABS16  : 16-bit data/code address in .rodata/.data (obj_elf r_abs16)
 *   R_PIC16_CALL11 : 11-bit CALL sym        (0x2000 | (addr_w & 0x7FF))
 *   R_PIC16_GOTO11 : 11-bit GOTO sym        (0x2800 | (addr_w & 0x7FF))
 *   R_PIC16_MOVLP  : 7-bit  MOVLP hi7(sym)  (0x3180 | ((addr_w >> 8) & 0x7F))
 *   R_PIC16_LO8    : 8-bit  MOVLW lo8(sym)  (0x3000 | (addr & 0xFF))
 *   R_PIC16_HI8    : 8-bit  MOVLW hi8(sym)  (0x3000 | ((addr >> 8) & 0xFF))
 * ========================================================================= */

#define R_PIC16_CALL11 20u
#define R_PIC16_GOTO11 21u
#define R_PIC16_MOVLP  22u
#define R_PIC16_LO8    23u
#define R_PIC16_HI8    24u

/* =========================================================================
 * PIC16 Enhanced Mid-Range 7-Bit File Register & Core SFR Addresses
 * ========================================================================= */

#define PIC16_SFR_INDF0  0x00u
#define PIC16_SFR_INDF1  0x01u
#define PIC16_SFR_PCL    0x02u
#define PIC16_SFR_STATUS 0x03u /* bit 0 = C, bit 1 = DC, bit 2 = Z */
#define PIC16_SFR_FSR0L  0x04u
#define PIC16_SFR_FSR0H  0x05u
#define PIC16_SFR_FSR1L  0x06u
#define PIC16_SFR_FSR1H  0x07u
#define PIC16_SFR_BSR    0x08u
#define PIC16_SFR_WREG   0x09u
#define PIC16_SFR_PCLATH 0x0Au
#define PIC16_SFR_INTCON 0x0Bu

/* Unbanked Common RAM emitter internal scratch bytes (AT0..AT9 at 0x76..0x7F) */
#define PIC16_AT0 0x76u
#define PIC16_AT1 0x77u
#define PIC16_AT2 0x78u
#define PIC16_AT3 0x79u
#define PIC16_AT4 0x7Au

/* Byte-oriented instruction destination select bit (d) */
#define PIC16_W 0u /* result -> WREG */
#define PIC16_F 1u /* result -> file register f */

/* Indirect addressing FSR index (n) & pre/post mode bits (mm) */
#define PIC16_FSR0 0u
#define PIC16_FSR1 1u

#define PIC16_IND_PREINC  0u /* ++FSRn */
#define PIC16_IND_PREDEC  1u /* --FSRn */
#define PIC16_IND_POSTINC 2u /* FSRn++ */
#define PIC16_IND_POSTDEC 3u /* FSRn-- */

/* =========================================================================
 * Encoder Context, Fixups & Branch Targets
 * ========================================================================= */

typedef enum {
    PIC16_FIX_BRA9_BLK = 0, /* 1-word BRA k9 to block_id ([-256, +255] words) */
    PIC16_FIX_LONG_JMP_BLK, /* 2-word MOVLP + GOTO to block_id via .Lfn<idx> */
    PIC16_FIX_GOTO11_BLK,   /* 1-word GOTO k11 to block_id via .Lfn<idx> */
} Pic16FixKind;

typedef struct {
    Pic16FixKind kind;
    uint64_t     pos;      /* byte offset within cur_sec */
    uint32_t     target_b; /* redirected block ID */
} Pic16Fixup;

typedef struct {
    bool     is_blk;
    uint32_t blk_id;
    uint64_t patch_pos[4];
    uint32_t patch_cnt;
} Pic16BrTarget;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 use_bra; /* true => 1-word BRA; false => 2-word MOVLP+GOTO */
    bool                 encode_err;

    /* Intra-block FSR0 value tracking: FSR0 == fsr0_base + fsr0_disp. */
    bool                 fsr0_valid;
    MPReg                fsr0_base;
    int16_t              fsr0_disp;

    /* Per-function block branch fixups */
    Pic16Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} Pic16EncCtx;

/* =========================================================================
 * Register, Section & Fixup Helpers
 * ========================================================================= */

static uint8_t rlo(MPReg r) {
    static const uint8_t ADDR[16] = {
        0x20u, 0x22u, 0x24u, 0x26u, 0x28u, 0x2Au, 0x2Cu, 0x2Eu,
        0x70u, 0x72u, 0x74u, 0x30u, PIC16_SFR_FSR1L,
        0x20u, 0x20u, 0x20u
    };
    return ADDR[(uint32_t)r & 15u];
}

static uint8_t rhi(MPReg r) {
    static const uint8_t ADDR[16] = {
        0x21u, 0x23u, 0x25u, 0x27u, 0x29u, 0x2Bu, 0x2Du, 0x2Fu,
        0x71u, 0x73u, 0x75u, 0x31u, PIC16_SFR_FSR1H,
        0x21u, 0x21u, 0x21u
    };
    return ADDR[(uint32_t)r & 15u];
}

static void fsr0_invalidate_all(Pic16EncCtx *ctx) {
    ctx->fsr0_valid = false;
}

static void fsr0_invalidate_reg(Pic16EncCtx *ctx, MPReg r) {
    if (ctx->fsr0_valid && ctx->fsr0_base == r) ctx->fsr0_valid = false;
}

static uint32_t redir_blk(const Pic16EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Pic16EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit14(Pic16EncCtx *ctx, uint16_t word) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, (uint16_t)(word & 0x3FFFu));
}

static void add_fixup(Pic16EncCtx *ctx, Pic16FixKind kind, uint64_t pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Pic16Fixup *nf = (Pic16Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Pic16Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Pic16Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->pos      = pos;
    fx->target_b = target_b;
}

static MCond pic16_invert_cond(MCond cc) {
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
 * PIC16F1xxx DS40001802 Table 36-3 14-Bit Instruction Encoders
 * (All 14-bit words stored in low 14 bits of little-endian 16-bit slots)
 * ========================================================================= */

/* Full Enhanced Mid-Range PIC16 14-bit opcode reference macros */
#define PIC16_OP_NOP             0x0000u
#define PIC16_OP_RESET           0x0001u /* software RESET / TRAP */
#define PIC16_OP_RETURN          0x0008u
#define PIC16_OP_RETFIE          0x0009u
#define PIC16_OP_CALLW           0x000Au
#define PIC16_OP_BRW             0x000Bu
#define PIC16_OP_MOVIW_M(n, mm)  ((uint16_t)(0x0010u | (((uint16_t)(n) & 1u) << 2u) | ((uint16_t)(mm) & 3u)))
#define PIC16_OP_MOVWI_M(n, mm)  ((uint16_t)(0x0018u | (((uint16_t)(n) & 1u) << 2u) | ((uint16_t)(mm) & 3u)))
#define PIC16_OP_MOVLB(k5)       ((uint16_t)(0x0020u | ((uint16_t)(k5) & 0x1Fu)))
#define PIC16_OP_SLEEP           0x0063u
#define PIC16_OP_CLRWDT          0x0064u
#define PIC16_OP_MOVWF(f)        ((uint16_t)(0x0080u | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_CLRW            0x0103u
#define PIC16_OP_CLRF(f)         ((uint16_t)(0x0180u | ((uint16_t)(f) & 0x7Fu)))

#define PIC16_OP_FD(base, f, d)  ((uint16_t)((base) | (((uint16_t)(d) & 1u) << 7u) | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_SUBWF(f, d)     PIC16_OP_FD(0x0200u, (f), (d))
#define PIC16_OP_DECF(f, d)      PIC16_OP_FD(0x0300u, (f), (d))
#define PIC16_OP_IORWF(f, d)     PIC16_OP_FD(0x0400u, (f), (d))
#define PIC16_OP_ANDWF(f, d)     PIC16_OP_FD(0x0500u, (f), (d))
#define PIC16_OP_XORWF(f, d)     PIC16_OP_FD(0x0600u, (f), (d))
#define PIC16_OP_ADDWF(f, d)     PIC16_OP_FD(0x0700u, (f), (d))
#define PIC16_OP_MOVF(f, d)      PIC16_OP_FD(0x0800u, (f), (d))
#define PIC16_OP_COMF(f, d)      PIC16_OP_FD(0x0900u, (f), (d))
#define PIC16_OP_INCF(f, d)      PIC16_OP_FD(0x0A00u, (f), (d))
#define PIC16_OP_DECFSZ(f, d)    PIC16_OP_FD(0x0B00u, (f), (d))
#define PIC16_OP_RRF(f, d)       PIC16_OP_FD(0x0C00u, (f), (d))
#define PIC16_OP_RLF(f, d)       PIC16_OP_FD(0x0D00u, (f), (d))
#define PIC16_OP_SWAPF(f, d)     PIC16_OP_FD(0x0E00u, (f), (d))
#define PIC16_OP_INCFSZ(f, d)    PIC16_OP_FD(0x0F00u, (f), (d))

#define PIC16_OP_BIT(base, f, b) ((uint16_t)((base) | (((uint16_t)(b) & 7u) << 7u) | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_BCF(f, b)       PIC16_OP_BIT(0x1000u, (f), (b))
#define PIC16_OP_BSF(f, b)       PIC16_OP_BIT(0x1400u, (f), (b))
#define PIC16_OP_BTFSC(f, b)     PIC16_OP_BIT(0x1800u, (f), (b))
#define PIC16_OP_BTFSS(f, b)     PIC16_OP_BIT(0x1C00u, (f), (b))

#define PIC16_OP_CALL(k11)       ((uint16_t)(0x2000u | ((uint16_t)(k11) & 0x7FFu)))
#define PIC16_OP_GOTO(k11)       ((uint16_t)(0x2800u | ((uint16_t)(k11) & 0x7FFu)))

#define PIC16_OP_MOVLW(k8)       ((uint16_t)(0x3000u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_ADDFSR(n, k6)   ((uint16_t)(0x3100u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))
#define PIC16_OP_MOVLP(k7)       ((uint16_t)(0x3180u | ((uint16_t)(k7) & 0x7Fu)))
#define PIC16_OP_BRA(k9)         ((uint16_t)(0x3200u | ((uint16_t)(k9) & 0x1FFu)))
#define PIC16_OP_RETLW(k8)       ((uint16_t)(0x3400u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_LSLF(f, d)      PIC16_OP_FD(0x3500u, (f), (d))
#define PIC16_OP_LSRF(f, d)      PIC16_OP_FD(0x3600u, (f), (d))
#define PIC16_OP_ASRF(f, d)      PIC16_OP_FD(0x3700u, (f), (d))
#define PIC16_OP_IORLW(k8)       ((uint16_t)(0x3800u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_ANDLW(k8)       ((uint16_t)(0x3900u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_XORLW(k8)       ((uint16_t)(0x3A00u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_SUBWFB(f, d)    PIC16_OP_FD(0x3B00u, (f), (d))
#define PIC16_OP_SUBLW(k8)       ((uint16_t)(0x3C00u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_ADDWFC(f, d)    PIC16_OP_FD(0x3D00u, (f), (d))
#define PIC16_OP_ADDLW(k8)       ((uint16_t)(0x3E00u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_MOVIW_K(n, k6)  ((uint16_t)(0x3F00u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))
#define PIC16_OP_MOVWI_K(n, k6)  ((uint16_t)(0x3F80u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))

/* Control & Special */
static uint16_t pic16_reset(void)  { return PIC16_OP_RESET; }
static uint16_t pic16_return(void) { return PIC16_OP_RETURN; }
static uint16_t pic16_callw(void)  { return PIC16_OP_CALLW; }
static uint16_t pic16_brw(void)    { return PIC16_OP_BRW; }

/* Literal operations */
static uint16_t pic16_movlw(uint8_t k) { return PIC16_OP_MOVLW(k); }
static uint16_t pic16_andlw(uint8_t k) { return PIC16_OP_ANDLW(k); }
static uint16_t pic16_xorlw(uint8_t k) { return PIC16_OP_XORLW(k); }
static uint16_t pic16_movlp(uint8_t k) { return PIC16_OP_MOVLP(k); }

/* Enhanced FSR & Indirect addressing */
static uint16_t pic16_addfsr(uint8_t fsr, int32_t k6) {
    return PIC16_OP_ADDFSR(fsr, (uint32_t)k6 & 0x3Fu);
}
static uint16_t pic16_moviw_mode(uint8_t fsr, uint8_t mm) {
    return PIC16_OP_MOVIW_M(fsr, mm);
}
static uint16_t pic16_movwi_mode(uint8_t fsr, uint8_t mm) {
    return PIC16_OP_MOVWI_M(fsr, mm);
}
static uint16_t pic16_moviw_off(uint8_t fsr, int32_t k6) {
    return PIC16_OP_MOVIW_K(fsr, (uint32_t)k6 & 0x3Fu);
}
static uint16_t pic16_movwi_off(uint8_t fsr, int32_t k6) {
    return PIC16_OP_MOVWI_K(fsr, (uint32_t)k6 & 0x3Fu);
}

/* Byte-oriented file register operations */
static uint16_t pic16_fd(uint16_t base, uint8_t f, uint8_t d) {
    return PIC16_OP_FD(base, f, d);
}
static uint16_t pic16_movwf(uint8_t f)             { return PIC16_OP_MOVWF(f); }
static uint16_t pic16_clrf(uint8_t f)              { return PIC16_OP_CLRF(f); }
static uint16_t pic16_subwf(uint8_t f, uint8_t d)  { return PIC16_OP_SUBWF(f, d); }
static uint16_t pic16_decf(uint8_t f, uint8_t d)   { return PIC16_OP_DECF(f, d); }
static uint16_t pic16_iorwf(uint8_t f, uint8_t d)  { return PIC16_OP_IORWF(f, d); }
static uint16_t pic16_andwf(uint8_t f, uint8_t d)  { return PIC16_OP_ANDWF(f, d); }
static uint16_t pic16_xorwf(uint8_t f, uint8_t d)  { return PIC16_OP_XORWF(f, d); }
static uint16_t pic16_addwf(uint8_t f, uint8_t d)  { return PIC16_OP_ADDWF(f, d); }
static uint16_t pic16_movf(uint8_t f, uint8_t d)   { return PIC16_OP_MOVF(f, d); }
static uint16_t pic16_comf(uint8_t f, uint8_t d)   { return PIC16_OP_COMF(f, d); }
static uint16_t pic16_incf(uint8_t f, uint8_t d)   { return PIC16_OP_INCF(f, d); }
static uint16_t pic16_decfsz(uint8_t f, uint8_t d) { return PIC16_OP_DECFSZ(f, d); }
static uint16_t pic16_rrf(uint8_t f, uint8_t d)    { return PIC16_OP_RRF(f, d); }
static uint16_t pic16_rlf(uint8_t f, uint8_t d)    { return PIC16_OP_RLF(f, d); }
static uint16_t pic16_swapf(uint8_t f, uint8_t d)  { return PIC16_OP_SWAPF(f, d); }
static uint16_t pic16_lslf(uint8_t f, uint8_t d)   { return PIC16_OP_LSLF(f, d); }
static uint16_t pic16_lsrf(uint8_t f, uint8_t d)   { return PIC16_OP_LSRF(f, d); }
static uint16_t pic16_asrf(uint8_t f, uint8_t d)   { return PIC16_OP_ASRF(f, d); }
static uint16_t pic16_subwfb(uint8_t f, uint8_t d) { return PIC16_OP_SUBWFB(f, d); }
static uint16_t pic16_addwfc(uint8_t f, uint8_t d) { return PIC16_OP_ADDWFC(f, d); }

/* Bit-oriented file register operations */
static uint16_t pic16_bcf(uint8_t f, uint8_t b)   { return PIC16_OP_BCF(f, b); }
static uint16_t pic16_btfsc(uint8_t f, uint8_t b) { return PIC16_OP_BTFSC(f, b); }
static uint16_t pic16_btfss(uint8_t f, uint8_t b) { return PIC16_OP_BTFSS(f, b); }

/* Branch / Call / Goto */
static uint16_t pic16_bra(int32_t disp_words) {
    return PIC16_OP_BRA((uint32_t)disp_words & 0x1FFu);
}

static void emit_call_sym(Pic16EncCtx *ctx, uint32_t sym_idx, int64_t addend) {
    uint64_t pos = cur_pos(ctx);
    emit14(ctx, pic16_movlp(0u));
    emit14(ctx, PIC16_OP_CALL(0u));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, R_PIC16_MOVLP, addend);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos + 2u, sym_idx, R_PIC16_CALL11, addend);
}

static void emit_movlw_reloc(Pic16EncCtx *ctx, uint32_t sym_idx,
                             uint32_t reloc_type, int64_t addend) {
    uint64_t pos = cur_pos(ctx);
    emit14(ctx, pic16_movlw(0u));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, reloc_type, addend);
}

/* =========================================================================
 * Branch Patching & Target Abstraction (Block vs. Inline Forward Label)
 * ========================================================================= */

static bool patch_bra(Pic16EncCtx *ctx, uint64_t br_pos, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -256 || disp > 255) return false;
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, br_pos, pic16_bra((int32_t)disp));
    return true;
}

static Pic16BrTarget br_target_blk(uint32_t blk_id) {
    Pic16BrTarget t;
    memset(&t, 0, sizeof(t));
    t.is_blk = true;
    t.blk_id = blk_id;
    return t;
}

static Pic16BrTarget br_target_inline(void) {
    Pic16BrTarget t;
    memset(&t, 0, sizeof(t));
    t.is_blk = false;
    return t;
}

static void emit_tgt_bra(Pic16EncCtx *ctx, Pic16BrTarget *tgt) {
    uint64_t pos = cur_pos(ctx);
    emit14(ctx, pic16_bra(0));
    if (tgt->is_blk) {
        add_fixup(ctx, PIC16_FIX_BRA9_BLK, pos, tgt->blk_id);
    } else {
        if (tgt->patch_cnt >= 4u) abort();
        tgt->patch_pos[tgt->patch_cnt++] = pos;
    }
}

static void emit_tgt_long_jmp(Pic16EncCtx *ctx, Pic16BrTarget *tgt) {
    if (!tgt->is_blk) {
        emit_tgt_bra(ctx, tgt);
        return;
    }
    uint64_t pos = cur_pos(ctx);
    emit14(ctx, pic16_movlp(0u));
    emit14(ctx, PIC16_OP_GOTO(0u));
    add_fixup(ctx, PIC16_FIX_LONG_JMP_BLK, pos, tgt->blk_id);
}

static void emit_tgt_jmp(Pic16EncCtx *ctx, Pic16BrTarget *tgt, bool use_bra) {
    if (!tgt->is_blk || use_bra) emit_tgt_bra(ctx, tgt);
    else                         emit_tgt_long_jmp(ctx, tgt);
}

/*
 * Emit a conditional branch on bit `b` of file register `f`:
 *   jump_if_set == true  => jump to `tgt` when bit (f, b) == 1
 *   jump_if_set == false => jump to `tgt` when bit (f, b) == 0
 *
 * Because BTFSC/BTFSS only skips a SINGLE 14-bit word:
 *   - Short (1-word BRA): BTFSC/BTFSS f, b ; BRA tgt
 *   - Long (2-word MOVLP+GOTO): inverted BTFSS/BTFSC f, b ; BRA +2 ; MOVLP tgt ; GOTO tgt
 */
static void emit_skip_jmp(Pic16EncCtx *ctx, uint8_t f, uint8_t b,
                          bool jump_if_set, Pic16BrTarget *tgt, bool use_bra) {
    if (!tgt->is_blk || use_bra) {
        emit14(ctx, jump_if_set ? pic16_btfsc(f, b) : pic16_btfss(f, b));
        emit_tgt_bra(ctx, tgt);
    } else {
        emit14(ctx, jump_if_set ? pic16_btfss(f, b) : pic16_btfsc(f, b));
        emit14(ctx, pic16_bra(2));
        emit_tgt_long_jmp(ctx, tgt);
    }
}

static void bind_inline_target(Pic16EncCtx *ctx, const Pic16BrTarget *tgt) {
    uint64_t dst = cur_pos(ctx);
    for (uint32_t i = 0u; i < tgt->patch_cnt; ++i) {
        if (!patch_bra(ctx, tgt->patch_pos[i], dst)) {
            ctx->encode_err = true;
        }
    }
}

/* =========================================================================
 * Code Generation Helpers (100% Parity with pic16_asm.c)
 * ========================================================================= */

static void emit_mov_pair(Pic16EncCtx *ctx, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    emit14(ctx, pic16_movf(rlo(s), PIC16_W));
    emit14(ctx, pic16_movwf(rlo(d)));
    if (w >= 2u) {
        emit14(ctx, pic16_movf(rhi(s), PIC16_W));
        emit14(ctx, pic16_movwf(rhi(d)));
    }
}

static void emit_li_byte(Pic16EncCtx *ctx, uint8_t dst, uint8_t v) {
    if (v == 0u) {
        emit14(ctx, pic16_clrf(dst));
    } else {
        emit14(ctx, pic16_movlw(v));
        emit14(ctx, pic16_movwf(dst));
    }
}

static void emit_li_pair(Pic16EncCtx *ctx, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(ctx, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u) {
            emit14(ctx, pic16_movwf(rhi(d)));
        } else {
            emit_li_byte(ctx, rhi(d), hi);
        }
    }
}

static void emit_adj_fsr1(Pic16EncCtx *ctx, int16_t delta) {
    if (delta == 0) return;
    if (delta >= -32 && delta <= 31) {
        emit14(ctx, pic16_addfsr(PIC16_FSR1, (int32_t)delta));
        return;
    }
    if (delta >= -64 && delta <= 62) {
        int16_t half = (delta > 0) ? 31 : -32;
        emit14(ctx, pic16_addfsr(PIC16_FSR1, (int32_t)half));
        emit14(ctx, pic16_addfsr(PIC16_FSR1, (int32_t)(delta - half)));
        return;
    }
    uint16_t k = (uint16_t)delta;
    emit14(ctx, pic16_movlw((uint8_t)(k & 0xFFu)));
    emit14(ctx, pic16_addwf(PIC16_SFR_FSR1L, PIC16_F));
    emit14(ctx, pic16_movlw((uint8_t)((k >> 8u) & 0xFFu)));
    emit14(ctx, pic16_addwfc(PIC16_SFR_FSR1H, PIC16_F));
}

static void emit_addi(Pic16EncCtx *ctx, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    if (d == PIC_SP && s == PIC_SP && w == 2u) {
        emit_adj_fsr1(ctx, (int16_t)k);
        return;
    }
    uint8_t lo = (uint8_t)(k & 0xFFu);
    uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
    if (w == 1u) {
        if (lo == 0u) {
            emit_mov_pair(ctx, d, s, 1u);
        } else if (lo == 1u) {
            if (d == s) {
                emit14(ctx, pic16_incf(rlo(d), PIC16_F));
            } else {
                emit14(ctx, pic16_incf(rlo(s), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            }
        } else if (lo == 0xFFu) {
            if (d == s) {
                emit14(ctx, pic16_decf(rlo(d), PIC16_F));
            } else {
                emit14(ctx, pic16_decf(rlo(s), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            }
        } else {
            emit14(ctx, pic16_movlw(lo));
            if (d == s) {
                emit14(ctx, pic16_addwf(rlo(d), PIC16_F));
            } else {
                emit14(ctx, pic16_addwf(rlo(s), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            }
        }
        return;
    }
    if (k == 0u) {
        emit_mov_pair(ctx, d, s, 2u);
        return;
    }
    if (k == 1u && d == s) {
        emit14(ctx, pic16_incf(rlo(d), PIC16_F));
        emit14(ctx, pic16_btfsc(PIC16_SFR_STATUS, 2u));
        emit14(ctx, pic16_incf(rhi(d), PIC16_F));
        return;
    }
    if (k == 0xFFFFu && d == s) {
        emit14(ctx, pic16_movlw(1u));
        emit14(ctx, pic16_subwf(rlo(d), PIC16_F));
        emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 0u));
        emit14(ctx, pic16_decf(rhi(d), PIC16_F));
        return;
    }
    if (lo == 0u) {
        if (d != s) {
            emit14(ctx, pic16_movf(rlo(s), PIC16_W));
            emit14(ctx, pic16_movwf(rlo(d)));
        }
        if (hi == 1u) {
            if (d == s) {
                emit14(ctx, pic16_incf(rhi(d), PIC16_F));
            } else {
                emit14(ctx, pic16_incf(rhi(s), PIC16_W));
                emit14(ctx, pic16_movwf(rhi(d)));
            }
        } else if (hi == 0xFFu) {
            if (d == s) {
                emit14(ctx, pic16_decf(rhi(d), PIC16_F));
            } else {
                emit14(ctx, pic16_decf(rhi(s), PIC16_W));
                emit14(ctx, pic16_movwf(rhi(d)));
            }
        } else {
            emit14(ctx, pic16_movlw(hi));
            if (d == s) {
                emit14(ctx, pic16_addwf(rhi(d), PIC16_F));
            } else {
                emit14(ctx, pic16_addwf(rhi(s), PIC16_W));
                emit14(ctx, pic16_movwf(rhi(d)));
            }
        }
        return;
    }
    emit14(ctx, pic16_movlw(lo));
    if (d == s) {
        emit14(ctx, pic16_addwf(rlo(d), PIC16_F));
        emit14(ctx, pic16_movlw(hi));
        emit14(ctx, pic16_addwfc(rhi(d), PIC16_F));
    } else {
        emit14(ctx, pic16_addwf(rlo(s), PIC16_W));
        emit14(ctx, pic16_movwf(rlo(d)));
        emit14(ctx, pic16_movlw(hi));
        emit14(ctx, pic16_addwfc(rhi(s), PIC16_W));
        emit14(ctx, pic16_movwf(rhi(d)));
    }
}

static void emit_load_fsr0(Pic16EncCtx *ctx, MPReg base, int16_t disp) {
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t delta = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (delta == 0) return;
        if (delta >= -32 && delta <= 31) {
            emit14(ctx, pic16_addfsr(PIC16_FSR0, delta));
            ctx->fsr0_disp = disp;
            return;
        }
    }
    uint16_t d = (uint16_t)disp;
    if (d == 0u) {
        emit14(ctx, pic16_movf(rlo(base), PIC16_W));
        emit14(ctx, pic16_movwf(PIC16_SFR_FSR0L));
        emit14(ctx, pic16_movf(rhi(base), PIC16_W));
        emit14(ctx, pic16_movwf(PIC16_SFR_FSR0H));
    } else {
        uint8_t lo = (uint8_t)(d & 0xFFu);
        uint8_t hi = (uint8_t)((d >> 8u) & 0xFFu);
        if (lo == 0u) {
            emit14(ctx, pic16_movf(rlo(base), PIC16_W));
            emit14(ctx, pic16_movwf(PIC16_SFR_FSR0L));
            emit14(ctx, pic16_movlw(hi));
            emit14(ctx, pic16_addwf(rhi(base), PIC16_W));
            emit14(ctx, pic16_movwf(PIC16_SFR_FSR0H));
        } else {
            emit14(ctx, pic16_movlw(lo));
            emit14(ctx, pic16_addwf(rlo(base), PIC16_W));
            emit14(ctx, pic16_movwf(PIC16_SFR_FSR0L));
            emit14(ctx, pic16_movlw(hi));
            emit14(ctx, pic16_addwfc(rhi(base), PIC16_W));
            emit14(ctx, pic16_movwf(PIC16_SFR_FSR0H));
        }
    }
    ctx->fsr0_valid = true;
    ctx->fsr0_base  = base;
    ctx->fsr0_disp  = disp;
}

static void emit_load(Pic16EncCtx *ctx, MPReg dst, MPReg base, int16_t disp, uint8_t w) {
    /* PIC16F1xxx 1-TCY indexed stack access: MOVIW k[FSR1] for k in -32..+31. */
    if (base == PIC_SP && disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit14(ctx, pic16_moviw_off(PIC16_FSR1, (int32_t)disp));
        emit14(ctx, pic16_movwf(rlo(dst)));
        if (w >= 2u) {
            emit14(ctx, pic16_moviw_off(PIC16_FSR1, (int32_t)disp + 1));
            emit14(ctx, pic16_movwf(rhi(dst)));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    /* Fast path: if FSR0 already tracks `base`, use MOVIW rel[FSR0] directly. */
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (rel >= -32 && rel <= (w == 1u ? 31 : 30)) {
            emit14(ctx, pic16_moviw_off(PIC16_FSR0, rel));
            emit14(ctx, pic16_movwf(rlo(dst)));
            if (w >= 2u) {
                emit14(ctx, pic16_moviw_off(PIC16_FSR0, rel + 1));
                emit14(ctx, pic16_movwf(rhi(dst)));
            }
            fsr0_invalidate_reg(ctx, dst);
            return;
        }
    }
    /* If disp fits in -32..+30, load base into FSR0 (disp=0) and use MOVIW disp[FSR0]. */
    if (disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit_load_fsr0(ctx, base, 0);
        emit14(ctx, pic16_moviw_off(PIC16_FSR0, (int32_t)disp));
        emit14(ctx, pic16_movwf(rlo(dst)));
        if (w >= 2u) {
            emit14(ctx, pic16_moviw_off(PIC16_FSR0, (int32_t)disp + 1));
            emit14(ctx, pic16_movwf(rhi(dst)));
        }
        fsr0_invalidate_reg(ctx, dst);
        return;
    }
    emit_load_fsr0(ctx, base, disp);
    if (w == 1u) {
        emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
        emit14(ctx, pic16_movwf(rlo(dst)));
    } else {
        emit14(ctx, pic16_moviw_mode(PIC16_FSR0, PIC16_IND_POSTINC));
        emit14(ctx, pic16_movwf(rlo(dst)));
        emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
        emit14(ctx, pic16_movwf(rhi(dst)));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
    fsr0_invalidate_reg(ctx, dst);
}

static void emit_store(Pic16EncCtx *ctx, MPReg src, MPReg base, int16_t disp, uint8_t w) {
    if (base == PIC_SP && disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit14(ctx, pic16_movf(rlo(src), PIC16_W));
        emit14(ctx, pic16_movwi_off(PIC16_FSR1, (int32_t)disp));
        if (w >= 2u) {
            emit14(ctx, pic16_movf(rhi(src), PIC16_W));
            emit14(ctx, pic16_movwi_off(PIC16_FSR1, (int32_t)disp + 1));
        }
        return;
    }
    if (ctx->fsr0_valid && ctx->fsr0_base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0_disp;
        if (rel >= -32 && rel <= (w == 1u ? 31 : 30)) {
            emit14(ctx, pic16_movf(rlo(src), PIC16_W));
            emit14(ctx, pic16_movwi_off(PIC16_FSR0, rel));
            if (w >= 2u) {
                emit14(ctx, pic16_movf(rhi(src), PIC16_W));
                emit14(ctx, pic16_movwi_off(PIC16_FSR0, rel + 1));
            }
            return;
        }
    }
    if (disp >= -32 && disp <= (w == 1u ? 31 : 30)) {
        emit_load_fsr0(ctx, base, 0);
        emit14(ctx, pic16_movf(rlo(src), PIC16_W));
        emit14(ctx, pic16_movwi_off(PIC16_FSR0, (int32_t)disp));
        if (w >= 2u) {
            emit14(ctx, pic16_movf(rhi(src), PIC16_W));
            emit14(ctx, pic16_movwi_off(PIC16_FSR0, (int32_t)disp + 1));
        }
        return;
    }
    emit_load_fsr0(ctx, base, disp);
    if (w == 1u) {
        emit14(ctx, pic16_movf(rlo(src), PIC16_W));
        emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
    } else {
        emit14(ctx, pic16_movf(rlo(src), PIC16_W));
        emit14(ctx, pic16_movwi_mode(PIC16_FSR0, PIC16_IND_POSTINC));
        emit14(ctx, pic16_movf(rhi(src), PIC16_W));
        emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
        ctx->fsr0_disp = (int16_t)(ctx->fsr0_disp + 1);
    }
}

static void emit_br_cmp(Pic16EncCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                        MCond cc, uint8_t w, Pic16BrTarget *tgt, bool use_bra) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = is_imm ? (uint16_t)rhs_op->u.imm : 0u;
    MPReg rhs    = is_imm ? PIC_R0 : rhs_op->u.preg;
    if (w == 1u) imm &= 0xFFu;

    if (is_imm) {
        uint16_t smax = (w == 1u) ? 0x7Fu : 0x7FFFu;
        uint16_t umax = (w == 1u) ? 0xFFu : 0xFFFFu;
        if (cc == MCOND_GT) {
            if (imm == smax) return;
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
        uint8_t msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        emit_skip_jmp(ctx, msb, 7u, (cc == MCOND_LT), tgt, use_bra);
        return;
    }

    /* Fast zero checks for EQ / NE. */
    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) {
            emit14(ctx, pic16_movf(rlo(lhs), PIC16_F));
        } else {
            emit14(ctx, pic16_movf(rlo(lhs), PIC16_W));
            emit14(ctx, pic16_iorwf(rhi(lhs), PIC16_W));
        }
        emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, (cc == MCOND_EQ), tgt, use_bra);
        return;
    }

    /* EQ / NE. */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
            else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_xorwf(rlo(lhs), PIC16_W));
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, (cc == MCOND_EQ), tgt, use_bra);
            return;
        }
        if (cc == MCOND_NE) {
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
            else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_xorwf(rlo(lhs), PIC16_W));
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, false, tgt, use_bra);
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
            else        emit14(ctx, pic16_movf(rhi(rhs), PIC16_W));
            emit14(ctx, pic16_xorwf(rhi(lhs), PIC16_W));
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, false, tgt, use_bra);
        } else {
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
            else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_xorwf(rlo(lhs), PIC16_W));
            emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 2u));
            uint64_t sk_pos = cur_pos(ctx);
            emit14(ctx, pic16_bra(0));
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
            else        emit14(ctx, pic16_movf(rhi(rhs), PIC16_W));
            emit14(ctx, pic16_xorwf(rhi(lhs), PIC16_W));
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, true, tgt, use_bra);
            if (!patch_bra(ctx, sk_pos, cur_pos(ctx))) ctx->encode_err = true;
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u): compute lhs - rhs, test STATUS.C. */
    if (cc == MCOND_CC || cc == MCOND_CS) {
        if (w == 1u) {
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
            else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_subwf(rlo(lhs), PIC16_W));
        } else {
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
            else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_subwf(rlo(lhs), PIC16_W));
            if (is_imm) emit14(ctx, pic16_movlw((uint8_t)((imm >> 8u) & 0xFFu)));
            else        emit14(ctx, pic16_movf(rhi(rhs), PIC16_W));
            emit14(ctx, pic16_subwfb(rhi(lhs), PIC16_W));
        }
        emit_skip_jmp(ctx, PIC16_SFR_STATUS, 0u, (cc == MCOND_CS), tgt, use_bra);
        return;
    }

    /* Signed LT (<s) / GE (>=s): compare (lhs ^ sign) - (rhs ^ sign) using unsigned borrow.
     * XORLW 0x80 preserves STATUS.C on PIC16F1xxx. */
    if (w == 1u) {
        emit14(ctx, pic16_movf(rlo(lhs), PIC16_W));
        emit14(ctx, pic16_xorlw(128u));
        emit14(ctx, pic16_movwf(PIC16_AT1));
        if (is_imm) {
            emit14(ctx, pic16_movlw((uint8_t)((imm & 0xFFu) ^ 0x80u)));
        } else {
            emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
            emit14(ctx, pic16_xorlw(128u));
        }
        emit14(ctx, pic16_subwf(PIC16_AT1, PIC16_W));
    } else {
        if (is_imm) emit14(ctx, pic16_movlw((uint8_t)(imm & 0xFFu)));
        else        emit14(ctx, pic16_movf(rlo(rhs), PIC16_W));
        emit14(ctx, pic16_subwf(rlo(lhs), PIC16_W));
        emit14(ctx, pic16_movf(rhi(lhs), PIC16_W));
        emit14(ctx, pic16_xorlw(128u));
        emit14(ctx, pic16_movwf(PIC16_AT1));
        if (is_imm) {
            emit14(ctx, pic16_movlw((uint8_t)(((imm >> 8u) & 0xFFu) ^ 0x80u)));
        } else {
            emit14(ctx, pic16_movf(rhi(rhs), PIC16_W));
            emit14(ctx, pic16_xorlw(128u));
        }
        emit14(ctx, pic16_subwfb(PIC16_AT1, PIC16_W));
    }
    emit_skip_jmp(ctx, PIC16_SFR_STATUS, 0u, (cc == MCOND_GE), tgt, use_bra);
}

static void emit_shli(Pic16EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh >= 4u) {
            emit14(ctx, pic16_swapf(rlo(s), PIC16_W));
            emit14(ctx, pic16_andlw(240u));
            emit14(ctx, pic16_movwf(rlo(d)));
            for (uint32_t i = 4u; i < sh; ++i) emit14(ctx, pic16_lslf(rlo(d), PIC16_F));
            return;
        }
        if (sh == 1u && d != s) {
            emit14(ctx, pic16_lslf(rlo(s), PIC16_W));
            emit14(ctx, pic16_movwf(rlo(d)));
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) emit14(ctx, pic16_lslf(rlo(d), PIC16_F));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit14(ctx, pic16_swapf(rlo(s), PIC16_W));
        emit14(ctx, pic16_andlw(240u));
        emit14(ctx, pic16_movwf(rhi(d)));
        emit14(ctx, pic16_clrf(rlo(d)));
        for (uint32_t i = 12u; i < sh; ++i) emit14(ctx, pic16_lslf(rhi(d), PIC16_F));
        return;
    }
    if (sh >= 8u) {
        emit14(ctx, pic16_movf(rlo(s), PIC16_W));
        emit14(ctx, pic16_movwf(rhi(d)));
        emit14(ctx, pic16_clrf(rlo(d)));
        for (uint32_t i = 8u; i < sh; ++i) emit14(ctx, pic16_lslf(rhi(d), PIC16_F));
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit14(ctx, pic16_lslf(rlo(d), PIC16_F));
        emit14(ctx, pic16_rlf(rhi(d), PIC16_F));
    }
}

static void emit_shri(Pic16EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh >= 4u) {
            emit14(ctx, pic16_swapf(rlo(s), PIC16_W));
            emit14(ctx, pic16_andlw(15u));
            emit14(ctx, pic16_movwf(rlo(d)));
            for (uint32_t i = 4u; i < sh; ++i) emit14(ctx, pic16_lsrf(rlo(d), PIC16_F));
            return;
        }
        if (sh == 1u && d != s) {
            emit14(ctx, pic16_lsrf(rlo(s), PIC16_W));
            emit14(ctx, pic16_movwf(rlo(d)));
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) emit14(ctx, pic16_lsrf(rlo(d), PIC16_F));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit14(ctx, pic16_swapf(rhi(s), PIC16_W));
        emit14(ctx, pic16_andlw(15u));
        emit14(ctx, pic16_movwf(rlo(d)));
        emit14(ctx, pic16_clrf(rhi(d)));
        for (uint32_t i = 12u; i < sh; ++i) emit14(ctx, pic16_lsrf(rlo(d), PIC16_F));
        return;
    }
    if (sh >= 8u) {
        emit14(ctx, pic16_movf(rhi(s), PIC16_W));
        emit14(ctx, pic16_movwf(rlo(d)));
        emit14(ctx, pic16_clrf(rhi(d)));
        for (uint32_t i = 8u; i < sh; ++i) emit14(ctx, pic16_lsrf(rlo(d), PIC16_F));
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit14(ctx, pic16_lsrf(rhi(d), PIC16_F));
        emit14(ctx, pic16_rrf(rlo(d), PIC16_F));
    }
}

static void emit_sari(Pic16EncCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh == 1u && d != s) {
            emit14(ctx, pic16_asrf(rlo(s), PIC16_W));
            emit14(ctx, pic16_movwf(rlo(d)));
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) emit14(ctx, pic16_asrf(rlo(d), PIC16_F));
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh == 15u) {
        emit14(ctx, pic16_movlw(0u));
        emit14(ctx, pic16_btfsc(rhi(s), 7u));
        emit14(ctx, pic16_movlw(255u));
        emit14(ctx, pic16_movwf(rlo(d)));
        emit14(ctx, pic16_movwf(rhi(d)));
        return;
    }
    if (sh >= 8u) {
        emit14(ctx, pic16_movf(rhi(s), PIC16_W));
        emit14(ctx, pic16_movwf(rlo(d)));
        emit14(ctx, pic16_movlw(0u));
        emit14(ctx, pic16_btfsc(rlo(d), 7u));
        emit14(ctx, pic16_movlw(255u));
        emit14(ctx, pic16_movwf(rhi(d)));
        for (uint32_t i = 8u; i < sh; ++i) emit14(ctx, pic16_asrf(rlo(d), PIC16_F));
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit14(ctx, pic16_asrf(rhi(d), PIC16_F));
        emit14(ctx, pic16_rrf(rlo(d), PIC16_F));
    }
}

static void emit_var_shift(Pic16EncCtx *ctx, MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint8_t mask = (w == 1u) ? 7u : 15u;
    emit14(ctx, pic16_movf(rlo(cnt), PIC16_W));
    emit14(ctx, pic16_andlw(mask));
    emit14(ctx, pic16_movwf(PIC16_AT0));
    emit_mov_pair(ctx, d, a, w);

    /* Byte-shift fast path for cnt >= 8. */
    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        emit14(ctx, pic16_btfss(PIC16_AT0, 3u));
        uint64_t no8_pos = cur_pos(ctx);
        emit14(ctx, pic16_bra(0));
        if (op == MI_AVR_SHL) {
            emit14(ctx, pic16_movf(rlo(d), PIC16_W));
            emit14(ctx, pic16_movwf(rhi(d)));
            emit14(ctx, pic16_clrf(rlo(d)));
        } else {
            emit14(ctx, pic16_movf(rhi(d), PIC16_W));
            emit14(ctx, pic16_movwf(rlo(d)));
            emit14(ctx, pic16_clrf(rhi(d)));
        }
        emit14(ctx, pic16_bcf(PIC16_AT0, 3u));
        if (!patch_bra(ctx, no8_pos, cur_pos(ctx))) ctx->encode_err = true;
    }

    emit14(ctx, pic16_movf(PIC16_AT0, PIC16_F));
    emit14(ctx, pic16_btfsc(PIC16_SFR_STATUS, 2u));
    uint64_t done_pos = cur_pos(ctx);
    emit14(ctx, pic16_bra(0));

    uint64_t loop_pos = cur_pos(ctx);
    if (op == MI_AVR_SHL) {
        emit14(ctx, pic16_lslf(rlo(d), PIC16_F));
        if (w >= 2u) emit14(ctx, pic16_rlf(rhi(d), PIC16_F));
    } else if (op == MI_AVR_SHR) {
        if (w >= 2u) {
            emit14(ctx, pic16_lsrf(rhi(d), PIC16_F));
            emit14(ctx, pic16_rrf(rlo(d), PIC16_F));
        } else {
            emit14(ctx, pic16_lsrf(rlo(d), PIC16_F));
        }
    } else {
        if (w >= 2u) {
            emit14(ctx, pic16_asrf(rhi(d), PIC16_F));
            emit14(ctx, pic16_rrf(rlo(d), PIC16_F));
        } else {
            emit14(ctx, pic16_asrf(rlo(d), PIC16_F));
        }
    }
    emit14(ctx, pic16_decfsz(PIC16_AT0, PIC16_F));
    uint64_t back_pos = cur_pos(ctx);
    emit14(ctx, pic16_bra(0));
    if (!patch_bra(ctx, back_pos, loop_pos)) ctx->encode_err = true;
    if (!patch_bra(ctx, done_pos, cur_pos(ctx))) ctx->encode_err = true;
}

/* =========================================================================
 * MIR Instruction Encoder
 * ========================================================================= */

static void encode_inst(Pic16EncCtx *ctx, const MFunc *mf, const MInst *ins) {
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
            emit_movlw_reloc(ctx, sym_idx, R_PIC16_LO8, off);
            emit14(ctx, pic16_movwf(rlo(d)));
            emit_movlw_reloc(ctx, sym_idx, R_PIC16_HI8, off);
            emit14(ctx, pic16_movwf(rhi(d)));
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
            emit14(ctx, pic16_movf(rhi(r), PIC16_W));
            emit14(ctx, pic16_movwi_mode(PIC16_FSR1, PIC16_IND_PREDEC));
            emit14(ctx, pic16_movf(rlo(r), PIC16_W));
            emit14(ctx, pic16_movwi_mode(PIC16_FSR1, PIC16_IND_PREDEC));
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            emit14(ctx, pic16_moviw_mode(PIC16_FSR1, PIC16_IND_POSTINC));
            emit14(ctx, pic16_movwf(rlo(r)));
            emit14(ctx, pic16_moviw_mode(PIC16_FSR1, PIC16_IND_POSTINC));
            emit14(ctx, pic16_movwf(rhi(r)));
            return;
        }

        case MI_AVR_IN_SP:
            emit_mov_pair(ctx, ins->ops[0].u.preg, PIC_SP, 2u);
            return;

        case MI_AVR_OUT_SP:
            emit_mov_pair(ctx, PIC_SP, ins->ops[0].u.preg, 2u);
            return;

        case MI_AVR_ADJ_SP:
            emit_adj_fsr1(ctx, (int16_t)ins->ops[0].u.imm);
            return;

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_addwf(rlo(d), PIC16_F));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_addwfc(rhi(d), PIC16_F));
                }
            } else if (d == b) {
                emit14(ctx, pic16_movf(rlo(a), PIC16_W));
                emit14(ctx, pic16_addwf(rlo(d), PIC16_F));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(a), PIC16_W));
                    emit14(ctx, pic16_addwfc(rhi(d), PIC16_F));
                }
            } else {
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_addwf(rlo(a), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_addwfc(rhi(a), PIC16_W));
                    emit14(ctx, pic16_movwf(rhi(d)));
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
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_subwf(rlo(d), PIC16_F));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_subwfb(rhi(d), PIC16_F));
                }
            } else {
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_subwf(rlo(a), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_subwfb(rhi(a), PIC16_W));
                    emit14(ctx, pic16_movwf(rhi(d)));
                }
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint16_t base = (ins->op == MI_AVR_AND) ? 0x0500u
                          : (ins->op == MI_AVR_OR)  ? 0x0400u : 0x0600u;
            if (d == a) {
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_fd(base, rlo(d), PIC16_F));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_fd(base, rhi(d), PIC16_F));
                }
            } else if (d == b) {
                emit14(ctx, pic16_movf(rlo(a), PIC16_W));
                emit14(ctx, pic16_fd(base, rlo(d), PIC16_F));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(a), PIC16_W));
                    emit14(ctx, pic16_fd(base, rhi(d), PIC16_F));
                }
            } else {
                emit14(ctx, pic16_movf(rlo(b), PIC16_W));
                emit14(ctx, pic16_fd(base, rlo(a), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
                if (w >= 2u) {
                    emit14(ctx, pic16_movf(rhi(b), PIC16_W));
                    emit14(ctx, pic16_fd(base, rhi(a), PIC16_W));
                    emit14(ctx, pic16_movwf(rhi(d)));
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
            uint16_t base = (ins->op == MI_AVR_ANDI) ? 0x0500u
                          : (ins->op == MI_AVR_ORI)  ? 0x0400u : 0x0600u;
            if (ins->op == MI_AVR_ANDI && lo == 0u) {
                emit14(ctx, pic16_clrf(rlo(d)));
            } else if ((ins->op == MI_AVR_ANDI && lo == 0xFFu) ||
                       (ins->op == MI_AVR_ORI  && lo == 0u) ||
                       (ins->op == MI_AVR_XORI && lo == 0u)) {
                if (d != s) {
                    emit14(ctx, pic16_movf(rlo(s), PIC16_W));
                    emit14(ctx, pic16_movwf(rlo(d)));
                }
            } else if (ins->op == MI_AVR_ORI && lo == 0xFFu) {
                emit14(ctx, pic16_movlw(255u));
                emit14(ctx, pic16_movwf(rlo(d)));
            } else if (ins->op == MI_AVR_XORI && lo == 0xFFu) {
                if (d == s) {
                    emit14(ctx, pic16_comf(rlo(d), PIC16_F));
                } else {
                    emit14(ctx, pic16_comf(rlo(s), PIC16_W));
                    emit14(ctx, pic16_movwf(rlo(d)));
                }
            } else {
                emit14(ctx, pic16_movlw(lo));
                if (d == s) {
                    emit14(ctx, pic16_fd(base, rlo(d), PIC16_F));
                } else {
                    emit14(ctx, pic16_fd(base, rlo(s), PIC16_W));
                    emit14(ctx, pic16_movwf(rlo(d)));
                }
            }
            if (w >= 2u) {
                if (ins->op == MI_AVR_ANDI && hi == 0u) {
                    emit14(ctx, pic16_clrf(rhi(d)));
                } else if ((ins->op == MI_AVR_ANDI && hi == 0xFFu) ||
                           (ins->op == MI_AVR_ORI  && hi == 0u) ||
                           (ins->op == MI_AVR_XORI && hi == 0u)) {
                    if (d != s) {
                        emit14(ctx, pic16_movf(rhi(s), PIC16_W));
                        emit14(ctx, pic16_movwf(rhi(d)));
                    }
                } else if (ins->op == MI_AVR_ORI && hi == 0xFFu) {
                    emit14(ctx, pic16_movlw(255u));
                    emit14(ctx, pic16_movwf(rhi(d)));
                } else if (ins->op == MI_AVR_XORI && hi == 0xFFu) {
                    if (d == s) {
                        emit14(ctx, pic16_comf(rhi(d), PIC16_F));
                    } else {
                        emit14(ctx, pic16_comf(rhi(s), PIC16_W));
                        emit14(ctx, pic16_movwf(rhi(d)));
                    }
                } else {
                    emit14(ctx, pic16_movlw(hi));
                    if (d == s) {
                        emit14(ctx, pic16_fd(base, rhi(d), PIC16_F));
                    } else {
                        emit14(ctx, pic16_fd(base, rhi(s), PIC16_W));
                        emit14(ctx, pic16_movwf(rhi(d)));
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
            if (d != s) {
                emit14(ctx, pic16_movf(rlo(s), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            }
            emit14(ctx, pic16_clrf(rhi(d)));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                emit14(ctx, pic16_movf(rlo(s), PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            }
            emit14(ctx, pic16_movlw(0u));
            emit14(ctx, pic16_btfsc(rlo(d), 7u));
            emit14(ctx, pic16_movlw(255u));
            emit14(ctx, pic16_movwf(rhi(d)));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MCond cc  = ins->ops[3].u.cond;
            bool rhs_is_imm = (ins->ops[2].kind == MOP_IMM);
            bool disjoint   = (d != lhs) && (rhs_is_imm || d != ins->ops[2].u.preg);
            if (disjoint) {
                Pic16BrTarget e_tgt = br_target_inline();
                emit14(ctx, pic16_clrf(rlo(d)));
                emit14(ctx, pic16_clrf(rhi(d)));
                emit_br_cmp(ctx, lhs, &ins->ops[2], pic16_invert_cond(cc), w, &e_tgt, true);
                emit14(ctx, pic16_incf(rlo(d), PIC16_F));
                bind_inline_target(ctx, &e_tgt);
            } else {
                Pic16BrTarget t_tgt = br_target_inline();
                emit_br_cmp(ctx, lhs, &ins->ops[2], cc, w, &t_tgt, true);
                emit14(ctx, pic16_clrf(rlo(d)));
                emit14(ctx, pic16_clrf(rhi(d)));
                uint64_t e_br = cur_pos(ctx);
                emit14(ctx, pic16_bra(0));
                bind_inline_target(ctx, &t_tgt);
                emit14(ctx, pic16_movlw(1u));
                emit14(ctx, pic16_movwf(rlo(d)));
                emit14(ctx, pic16_clrf(rhi(d)));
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
                emit14(ctx, pic16_movf(rlo(cond), PIC16_F));
                emit14(ctx, pic16_btfsc(PIC16_SFR_STATUS, 2u));
                uint64_t e_br = cur_pos(ctx);
                emit14(ctx, pic16_bra(0));
                emit_mov_pair(ctx, d, tv, w);
                if (!patch_bra(ctx, e_br, cur_pos(ctx))) ctx->encode_err = true;
                return;
            }
            if (d == tv) {
                emit14(ctx, pic16_movf(rlo(cond), PIC16_F));
                emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 2u));
                uint64_t e_br = cur_pos(ctx);
                emit14(ctx, pic16_bra(0));
                emit_mov_pair(ctx, d, fv, w);
                if (!patch_bra(ctx, e_br, cur_pos(ctx))) ctx->encode_err = true;
                return;
            }
            emit14(ctx, pic16_movf(rlo(cond), PIC16_F));
            emit14(ctx, pic16_btfsc(PIC16_SFR_STATUS, 2u));
            uint64_t f_br = cur_pos(ctx);
            emit14(ctx, pic16_bra(0));
            emit_mov_pair(ctx, d, tv, w);
            uint64_t e_br = cur_pos(ctx);
            emit14(ctx, pic16_bra(0));
            if (!patch_bra(ctx, f_br, cur_pos(ctx))) ctx->encode_err = true;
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
            emit_load_fsr0(ctx, ptr, 0);
            if (w == 1u) {
                emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_AT0));
            } else {
                emit14(ctx, pic16_moviw_mode(PIC16_FSR0, PIC16_IND_POSTINC));
                emit14(ctx, pic16_movwf(PIC16_AT0));
                emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_AT1));
            }
            switch ((unsigned)rop) {
                case PIR_RMW_XCHG:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_ADD:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_addwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_addwfc(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_SUB:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_subwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_subwfb(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_AND:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_andwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_andwf(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_OR:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_iorwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_iorwf(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_XOR:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_xorwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_xorwf(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    break;
                case PIR_RMW_NAND:
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_andwf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    emit14(ctx, pic16_comf(PIC16_AT2, PIC16_F));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_andwf(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                        emit14(ctx, pic16_comf(PIC16_AT3, PIC16_F));
                    }
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    bool is_s   = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                    bool is_min = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                    if (is_s) {
                        if (w == 1u) {
                            emit14(ctx, pic16_movf(PIC16_AT0, PIC16_W));
                            emit14(ctx, pic16_xorlw(128u));
                            emit14(ctx, pic16_movwf(PIC16_AT4));
                            emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                            emit14(ctx, pic16_xorlw(128u));
                            emit14(ctx, pic16_subwf(PIC16_AT4, PIC16_W));
                        } else {
                            emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                            emit14(ctx, pic16_subwf(PIC16_AT0, PIC16_W));
                            emit14(ctx, pic16_movf(PIC16_AT1, PIC16_W));
                            emit14(ctx, pic16_xorlw(128u));
                            emit14(ctx, pic16_movwf(PIC16_AT4));
                            emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                            emit14(ctx, pic16_xorlw(128u));
                            emit14(ctx, pic16_subwfb(PIC16_AT4, PIC16_W));
                        }
                    } else {
                        emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                        emit14(ctx, pic16_subwf(PIC16_AT0, PIC16_W));
                        if (w >= 2u) {
                            emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                            emit14(ctx, pic16_subwfb(PIC16_AT1, PIC16_W));
                        }
                    }
                    emit14(ctx, is_min ? pic16_btfsc(PIC16_SFR_STATUS, 0u)
                                       : pic16_btfss(PIC16_SFR_STATUS, 0u));
                    uint64_t take_br = cur_pos(ctx);
                    emit14(ctx, pic16_bra(0));
                    emit14(ctx, pic16_movf(PIC16_AT0, PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(PIC16_AT1, PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    uint64_t done_br = cur_pos(ctx);
                    emit14(ctx, pic16_bra(0));
                    if (!patch_bra(ctx, take_br, cur_pos(ctx))) ctx->encode_err = true;
                    emit14(ctx, pic16_movf(rlo(val), PIC16_W));
                    emit14(ctx, pic16_movwf(PIC16_AT2));
                    if (w >= 2u) {
                        emit14(ctx, pic16_movf(rhi(val), PIC16_W));
                        emit14(ctx, pic16_movwf(PIC16_AT3));
                    }
                    if (!patch_bra(ctx, done_br, cur_pos(ctx))) ctx->encode_err = true;
                    break;
                }
                default:
                    ctx->encode_err = true;
                    break;
            }
            fsr0_invalidate_all(ctx);
            emit_load_fsr0(ctx, ptr, 0);
            if (w == 1u) {
                emit14(ctx, pic16_movf(PIC16_AT2, PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
                emit14(ctx, pic16_movf(PIC16_AT0, PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
            } else {
                emit14(ctx, pic16_movf(PIC16_AT2, PIC16_W));
                emit14(ctx, pic16_movwi_mode(PIC16_FSR0, PIC16_IND_POSTINC));
                emit14(ctx, pic16_movf(PIC16_AT3, PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
                emit14(ctx, pic16_movf(PIC16_AT0, PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d)));
                emit14(ctx, pic16_movf(PIC16_AT1, PIC16_W));
                emit14(ctx, pic16_movwf(rhi(d)));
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
                emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
                emit14(ctx, pic16_movwf(rlo(d_old)));
                emit14(ctx, pic16_clrf(rhi(d_old)));
                emit14(ctx, pic16_movf(rlo(exp), PIC16_W));
                emit14(ctx, pic16_xorwf(rlo(d_old), PIC16_W));
                emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 2u));
                neq1 = cur_pos(ctx);
                emit14(ctx, pic16_bra(0));
                emit14(ctx, pic16_movf(rlo(des), PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
            } else {
                emit14(ctx, pic16_moviw_mode(PIC16_FSR0, PIC16_IND_POSTINC));
                emit14(ctx, pic16_movwf(rlo(d_old)));
                emit14(ctx, pic16_movf(PIC16_SFR_INDF0, PIC16_W));
                emit14(ctx, pic16_movwf(rhi(d_old)));
                emit14(ctx, pic16_movf(rlo(exp), PIC16_W));
                emit14(ctx, pic16_xorwf(rlo(d_old), PIC16_W));
                emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 2u));
                neq1 = cur_pos(ctx);
                emit14(ctx, pic16_bra(0));
                emit14(ctx, pic16_movf(rhi(exp), PIC16_W));
                emit14(ctx, pic16_xorwf(rhi(d_old), PIC16_W));
                emit14(ctx, pic16_btfss(PIC16_SFR_STATUS, 2u));
                neq2 = cur_pos(ctx);
                has_neq2 = true;
                emit14(ctx, pic16_bra(0));
                fsr0_invalidate_all(ctx);
                emit_load_fsr0(ctx, ptr, 0);
                emit14(ctx, pic16_movf(rlo(des), PIC16_W));
                emit14(ctx, pic16_movwi_mode(PIC16_FSR0, PIC16_IND_POSTINC));
                emit14(ctx, pic16_movf(rhi(des), PIC16_W));
                emit14(ctx, pic16_movwf(PIC16_SFR_INDF0));
            }
            emit14(ctx, pic16_movlw(1u));
            emit14(ctx, pic16_movwf(rlo(d_ok)));
            emit14(ctx, pic16_clrf(rhi(d_ok)));
            uint64_t end_br = cur_pos(ctx);
            emit14(ctx, pic16_bra(0));

            uint64_t neq_pos = cur_pos(ctx);
            if (!patch_bra(ctx, neq1, neq_pos)) ctx->encode_err = true;
            if (has_neq2 && !patch_bra(ctx, neq2, neq_pos)) ctx->encode_err = true;
            emit14(ctx, pic16_clrf(rlo(d_ok)));
            emit14(ctx, pic16_clrf(rhi(d_ok)));
            if (!patch_bra(ctx, end_br, cur_pos(ctx))) ctx->encode_err = true;
            fsr0_invalidate_all(ctx);
            return;
        }

        case MI_AVR_JMP: {
            Pic16BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[0].u.block_id));
            emit_tgt_jmp(ctx, &tgt, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            Pic16BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[1].u.block_id));
            if (w == 1u) {
                emit14(ctx, pic16_movf(rlo(r), PIC16_F));
            } else {
                emit14(ctx, pic16_movf(rlo(r), PIC16_W));
                emit14(ctx, pic16_iorwf(rhi(r), PIC16_W));
            }
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 2u, (ins->op == MI_AVR_BR_Z), &tgt, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            Pic16BrTarget tgt = br_target_blk(redir_blk(ctx, ins->ops[3].u.block_id));
            emit_br_cmp(ctx, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond,
                        w, &tgt, ctx->use_bra);
            return;
        }

        case MI_AVR_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            emit_call_sym(ctx, sym, 0);
            return;
        }

        case MI_AVR_ICALL: {
            /* Native PIC16F1xxx CALLW (2 TCY). */
            MPReg fn = ins->ops[0].u.preg;
            emit14(ctx, pic16_movf(rhi(fn), PIC16_W));
            emit14(ctx, pic16_movwf(PIC16_SFR_PCLATH));
            emit14(ctx, pic16_movf(rlo(fn), PIC16_W));
            emit14(ctx, pic16_callw());
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            /* Native PIC16F1xxx BRW inline jump table.
             *   Short mode (use_bra): 1-word BRA target[k] entries (index = idxL).
             *   Long mode  (!use_bra, num_entries <= 128): 2-word MOVLP+GOTO entries
             *     indexed by LSLF idxL, W (2 * idxL fits in 0..254). */
            MPReg idx     = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            Pic16BrTarget def_tgt = br_target_blk(redir_blk(ctx, jt->default_blk));

            emit14(ctx, pic16_movlw((uint8_t)(jt->num_entries & 0xFFu)));
            emit14(ctx, pic16_subwf(rlo(idx), PIC16_W));
            emit14(ctx, pic16_movlw((uint8_t)((jt->num_entries >> 8u) & 0xFFu)));
            emit14(ctx, pic16_subwfb(rhi(idx), PIC16_W));
            emit_skip_jmp(ctx, PIC16_SFR_STATUS, 0u, true, &def_tgt, ctx->use_bra);

            if (ctx->use_bra) {
                emit14(ctx, pic16_movf(rlo(idx), PIC16_W));
                emit14(ctx, pic16_brw());
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    Pic16BrTarget ct = br_target_blk(redir_blk(ctx, jt->targets[k]));
                    emit_tgt_bra(ctx, &ct);
                }
            } else if (jt->num_entries <= 128u) {
                emit14(ctx, pic16_lslf(rlo(idx), PIC16_W));
                emit14(ctx, pic16_brw());
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    Pic16BrTarget ct = br_target_blk(redir_blk(ctx, jt->targets[k]));
                    emit_tgt_long_jmp(ctx, &ct);
                }
            } else {
                emit14(ctx, pic16_movf(rlo(idx), PIC16_W));
                emit14(ctx, pic16_brw());
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t pos = cur_pos(ctx);
                    emit14(ctx, PIC16_OP_GOTO(0u));
                    add_fixup(ctx, PIC16_FIX_GOTO11_BLK, pos, redir_blk(ctx, jt->targets[k]));
                }
            }
            return;
        }

        case MI_AVR_RET:
            emit14(ctx, pic16_return());
            return;

        case MI_AVR_TRAP:
            emit14(ctx, pic16_reset());
            return;

        default:
            emit14(ctx, pic16_reset());
            ctx->encode_err = true;
            return;
    }
}

/* =========================================================================
 * Function & Module Object Emission
 * ========================================================================= */

static uint32_t pic16_est_inst_words(const MFunc *mf, const MInst *ins) {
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
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ICALL:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ZEXT8:       return 4u;
        case MI_AVR_SEXT8:       return 6u;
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
        case MI_AVR_ATOMIC_ST:   return 10u;
        case MI_AVR_SELECT:      return 14u;
        case MI_AVR_BR_CMP:      return 18u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 24u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI:        return 20u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 16u;
            return 10u + nent;
        }
        case MI_AVR_ATOMIC_RMW:  return 44u;
        case MI_AVR_ATOMIC_CAS:  return 40u;
        default:                 return 16u;
    }
}

static PirObjSymBind pic16_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool pic16_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Pic16EncCtx *ctx = (Pic16EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool pic16_emit_blocks_pass(Pic16EncCtx *ctx, const MFunc *mf,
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
                    inv.ops[2].u.cond     = pic16_invert_cond(ins->ops[2].u.cond);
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

static bool pic16_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Pic16EncCtx *ctx      = (Pic16EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;

    /* Build empty-JMP block redirection table (matching pic16_asm.c). */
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
    /* Break any empty-JMP cycle by pinning one canonical representative per cycle. */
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

    /* Estimate upper-bound emitted words to choose initial BRA vs MOVLP+GOTO mode. */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && redir[b] != b) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic16_est_inst_words(mf, &blk->insts.data[j]);
        }
    }
    uint32_t start_rlvl = (total_words <= 220u) ? 0u : 1u;

    /* Align function entry to 2 bytes (14-bit word stored in 16-bit LE slot). */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
    uint64_t fn_start         = cur_pos(ctx);
    uint32_t fn_sym           = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                   fn_start, 0u, pic16_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!actual_blk_off) abort();

    bool ok = false;
    for (uint32_t rlvl = start_rlvl; rlvl < 2u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len    = 0u;
        ctx->encode_err = false;
        ctx->fsr0_valid = false;
        ctx->use_bra    = (rlvl == 0u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        if (!pic16_emit_blocks_pass(ctx, mf, redir, actual_blk_off)) {
            ok = false;
            break;
        }

        /* Patch intra-function 9-bit BRA ([-256, +255] words); relax to MOVLP+GOTO on overflow. */
        bool bra_fail    = false;
        bool need_anchor = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const Pic16Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = actual_blk_off[fx->target_b];
            if (fx->kind == PIC16_FIX_BRA9_BLK) {
                if (!patch_bra(ctx, fx->pos, dst)) bra_fail = true;
            } else {
                need_anchor = true;
            }
        }
        if (bra_fail) {
            continue;
        }

        /* Emit R_PIC16_MOVLP + R_PIC16_GOTO11 relocations against local anchor .Lfn<idx>. */
        if (need_anchor) {
            char aname[64];
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t fn_base_sym = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                      fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const Pic16Fixup *fx = &ctx->fixups[fi];
                int64_t add = (int64_t)(actual_blk_off[fx->target_b] - fn_start);
                if (fx->kind == PIC16_FIX_LONG_JMP_BLK) {
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          fn_base_sym, R_PIC16_MOVLP, add);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos + 2u,
                                          fn_base_sym, R_PIC16_GOTO11, add);
                } else if (fx->kind == PIC16_FIX_GOTO11_BLK) {
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          fn_base_sym, R_PIC16_GOTO11, add);
                }
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir = NULL;
    free(actual_blk_off);
    free(redir);
    return ok;
}

static bool pic16_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                   const PirTargetSpec *target) {
    Pic16EncCtx *ctx = (Pic16EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool pic16_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Pic16EncCtx *ctx = (Pic16EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_pic16_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_pic16_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Pic16EncCtx *ctx = (Pic16EncCtx *)calloc(1u, sizeof(Pic16EncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = pic16_obj_emit_header;
    em->emit_function      = pic16_obj_emit_function;
    em->emit_globals       = pic16_obj_emit_globals;
    em->emit_module_footer = pic16_obj_emit_footer;
}

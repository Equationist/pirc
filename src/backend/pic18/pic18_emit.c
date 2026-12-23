/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Microchip PIC18 (PIC18F4520 / PIC18F46K22, pic18-unknown-elf)
 * Unified Dual-Mode Assembly & Direct ELF32 Little-Endian Emitter.
 *
 * Register file (Access Bank a=0, 0x00..0x1F — zero bank switching!):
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
#include "backend/pic18/pic_common.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* PIC18 ELF32 Relocation Types (SHT_RELA, EM_MCHP_PIC = 204, e_flags = 18) */
#define R_PIC18_CALL20 10u
#define R_PIC18_GOTO20 11u
#define R_PIC18_LO8    12u
#define R_PIC18_HI8    13u

/* Access Bank Scratch & SFR 12-Bit Addresses */
#define PIC_AT0          0x016u
#define PIC_AT1          0x017u
#define PIC_AT2          0x018u
#define PIC_AT3          0x019u
#define PIC_AT5          0x01Bu

#define PIC_SFR_STATUS   0xFD8u
#define PIC_SFR_FSR2L    0xFD9u
#define PIC_SFR_FSR2H    0xFDAu
#define PIC_SFR_PLUSW2   0xFDBu
#define PIC_SFR_INDF2    0xFDFu

#define PIC_SFR_FSR1L    0xFE1u
#define PIC_SFR_FSR1H    0xFE2u
#define PIC_SFR_PLUSW1   0xFE3u
#define PIC_SFR_POSTDEC1 0xFE5u
#define PIC_SFR_POSTINC1 0xFE6u
#define PIC_SFR_INDF1    0xFE7u

#define PIC_SFR_FSR0L    0xFE9u
#define PIC_SFR_FSR0H    0xFEAu
#define PIC_SFR_PLUSW0   0xFEBu
#define PIC_SFR_POSTDEC0 0xFEDu
#define PIC_SFR_POSTINC0 0xFEEu
#define PIC_SFR_INDF0    0xFEFu

#define PIC_SFR_INTCON   0xFF2u /* bit 7 = GIE */
#define PIC_SFR_PRODL    0xFF3u
#define PIC_SFR_PRODH    0xFF4u
#define PIC_SFR_PCL      0xFF9u
#define PIC_SFR_PCLATH   0xFFAu

#define PIC_W            0u /* result -> WREG */
#define PIC_F            1u /* result -> file register f */

typedef enum {
    PIC18_CC_BZ = 0,
    PIC18_CC_BNZ,
    PIC18_CC_BC,
    PIC18_CC_BNC,
    PIC18_CC_BN,
    PIC18_CC_BNN
} Pic18Bcc;

static const struct {
    const char *mn;
    uint16_t    op;
} PIC18_BCC_TBL[6] = {
    [PIC18_CC_BZ]  = { "BZ",  0xE000u },
    [PIC18_CC_BNZ] = { "BNZ", 0xE100u },
    [PIC18_CC_BC]  = { "BC",  0xE200u },
    [PIC18_CC_BNC] = { "BNC", 0xE300u },
    [PIC18_CC_BN]  = { "BN",  0xE600u },
    [PIC18_CC_BNN] = { "BNN", 0xE700u }
};

typedef enum {
    PIC18_FIX_BCC8_BLK = 0,
    PIC18_FIX_BRA11_BLK,
    PIC18_FIX_GOTO20_BLK,
    PIC18_FIX_BCC8_LOC,
    PIC18_FIX_BRA11_LOC
} Pic18FixKind;

typedef struct {
    Pic18FixKind kind;
    uint64_t     pos;
    uint32_t     target;   /* block ID or local label ID */
    uint16_t     bcc_base; /* 0xE000..0xE700 for BCC8 fixups */
} Pic18Fixup;

typedef struct {
    bool     is_blk;
    uint32_t id;
} Pic18Tgt;

typedef struct {
    PirAsmBaseCtx        base; /* MUST be first: pir_backend_emit_asm casts em.ctx to PirAsmBaseCtx* */
    FILE                *out; /* non-NULL in asm mode */
    PirObj              *obj; /* non-NULL in obj mode */
    const PirTargetSpec *target;
    const char          *lp;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    const uint32_t      *jt_syms;
    uint32_t             jt_count;
    bool                 use_short_br;
    bool                 use_bra;
    bool                 encode_err;
    PicFsr0State         fsr0;
    uint64_t            *local_off;
    uint32_t             local_len;
    uint32_t             local_cap;
    Pic18Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} Pic18EmitCtx;

/* =========================================================================
 * Register File Names & Addresses
 * ========================================================================= */

static bool pic18_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "W", "F", "WREG", "STATUS", "BSR", "PRODL", "PRODH", "PCL", "PCLATH", "INTCON",
        "FSR0L", "FSR0H", "INDF0", "POSTINC0", "POSTDEC0", "PREINC0", "PLUSW0",
        "FSR1L", "FSR1H", "INDF1", "POSTINC1", "POSTDEC1", "PREINC1", "PLUSW1",
        "FSR2L", "FSR2H", "INDF2", "POSTINC2", "POSTDEC2", "PREINC2", "PLUSW2",
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H",
        "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5", "AT6", "AT7", "AT8", "AT9"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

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

static const char *freg_name(uint16_t f) {
    static const char *const GP[32] = {
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H",
        "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5", "AT6", "AT7", "AT8", "AT9"
    };
    static const char *const SFR[35] = {
        "STATUS", "FSR2L", "FSR2H", "PLUSW2", "PREINC2", "POSTDEC2", "POSTINC2", "INDF2",
        "0xFE0",  "FSR1L", "FSR1H", "PLUSW1", "PREINC1", "POSTDEC1", "POSTINC1", "INDF1",
        "WREG",   "FSR0L", "FSR0H", "PLUSW0", "PREINC0", "POSTDEC0", "POSTINC0", "INDF0",
        "0xFF0",  "0xFF1", "0xFF2", "PRODL",  "PRODH",   "0xFF5",    "0xFF6",    "0xFF7",
        "0xFF8",  "PCL",   "PCLATH"
    };
    if (f < 32u) return GP[f];
    if (f >= PIC_SFR_STATUS && f <= PIC_SFR_PCLATH) return SFR[f - PIC_SFR_STATUS];
    return "0x000";
}

static uint32_t redir_blk(const Pic18EmitCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Pic18EmitCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit16(Pic18EmitCtx *ctx, uint16_t word) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, word);
}

static Pic18Tgt tgt_blk(uint32_t b) { Pic18Tgt t = { true,  b }; return t; }
static Pic18Tgt tgt_loc(uint32_t l) { Pic18Tgt t = { false, l }; return t; }

static uint32_t new_local(Pic18EmitCtx *ctx) {
    if (ctx->local_len == ctx->local_cap) {
        uint32_t nc = ctx->local_cap ? ctx->local_cap * 2u : 32u;
        uint64_t *nl = (uint64_t *)realloc(ctx->local_off, (size_t)nc * sizeof(uint64_t));
        if (!nl) abort();
        ctx->local_off = nl;
        ctx->local_cap = nc;
    }
    uint32_t id = ctx->local_len++;
    ctx->local_off[id] = 0u;
    return id;
}

static void bind_local(Pic18EmitCtx *ctx, uint32_t id) {
    if (ctx->out) {
        fprintf(ctx->out, "%sF%u_L%u:\n", ctx->lp, ctx->cur_fn_idx, id);
    } else {
        ctx->local_off[id] = cur_pos(ctx);
    }
}

static void add_fixup(Pic18EmitCtx *ctx, Pic18FixKind kind, uint64_t pos,
                      uint32_t target, uint16_t bcc_base) {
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
    fx->target   = target;
    fx->bcc_base = bcc_base;
}

/* =========================================================================
 * Dual-Mode Instruction Primitives (DS39631E Table 24-2)
 * ========================================================================= */

static void emit_fda(Pic18EmitCtx *ctx, uint16_t base, const char *mn, uint16_t f, uint8_t d) {
    if (ctx->out) {
        fprintf(ctx->out, "\t%s %s, %c\n", mn, freg_name(f), d ? 'F' : 'W');
    } else {
        emit16(ctx, (uint16_t)(base | (((uint16_t)d & 1u) << 9u) | (f & 0xFFu)));
    }
}

static void emit_fa(Pic18EmitCtx *ctx, uint16_t base, const char *mn, uint16_t f) {
    if (ctx->out) {
        fprintf(ctx->out, "\t%s %s\n", mn, freg_name(f));
    } else {
        emit16(ctx, (uint16_t)(base | (f & 0xFFu)));
    }
}

static void emit_lit(Pic18EmitCtx *ctx, uint16_t base, const char *mn, uint8_t k) {
    if (ctx->out) {
        fprintf(ctx->out, "\t%s %u\n", mn, (unsigned)k);
    } else {
        emit16(ctx, (uint16_t)(base | (uint16_t)k));
    }
}

static void emit_bit(Pic18EmitCtx *ctx, uint16_t base, const char *mn, uint16_t f, uint8_t b) {
    if (ctx->out) {
        fprintf(ctx->out, "\t%s %s, %u\n", mn, freg_name(f), (unsigned)b);
    } else {
        emit16(ctx, (uint16_t)(base | (((uint16_t)b & 7u) << 9u) | (f & 0xFFu)));
    }
}

static void emit_movff(Pic18EmitCtx *ctx, uint16_t fs12, uint16_t fd12) {
    if (ctx->out) {
        fprintf(ctx->out, "\tMOVFF %s, %s\n", freg_name(fs12), freg_name(fd12));
    } else {
        emit16(ctx, (uint16_t)(0xC000u | (fs12 & 0xFFFu)));
        emit16(ctx, (uint16_t)(0xF000u | (fd12 & 0xFFFu)));
    }
}

static void emit_xorlw(Pic18EmitCtx *ctx, uint8_t k)  { emit_lit(ctx, 0x0A00u, "XORLW", k); }
static void emit_andlw(Pic18EmitCtx *ctx, uint8_t k)  { emit_lit(ctx, 0x0B00u, "ANDLW", k); }
static void emit_mullw(Pic18EmitCtx *ctx, uint8_t k)  { emit_lit(ctx, 0x0D00u, "MULLW", k); }
static void emit_movlw(Pic18EmitCtx *ctx, uint8_t k)  { emit_lit(ctx, 0x0E00u, "MOVLW", k); }

static void emit_mulwf(Pic18EmitCtx *ctx, uint16_t f) { emit_fa(ctx, 0x0200u, "MULWF", f); }
static void emit_cpfseq(Pic18EmitCtx *ctx, uint16_t f){ emit_fa(ctx, 0x6200u, "CPFSEQ", f); }
static void emit_setf(Pic18EmitCtx *ctx, uint16_t f)  { emit_fa(ctx, 0x6800u, "SETF", f); }
static void emit_clrf(Pic18EmitCtx *ctx, uint16_t f)  { emit_fa(ctx, 0x6A00u, "CLRF", f); }
static void emit_movwf(Pic18EmitCtx *ctx, uint16_t f) { emit_fa(ctx, 0x6E00u, "MOVWF", f); }

static void emit_decf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x0400u, "DECF", f, d); }
static void emit_iorwf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x1000u, "IORWF", f, d); }
static void emit_andwf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x1400u, "ANDWF", f, d); }
static void emit_xorwf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x1800u, "XORWF", f, d); }
static void emit_comf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x1C00u, "COMF", f, d); }
static void emit_addwfc(Pic18EmitCtx *ctx, uint16_t f, uint8_t d) { emit_fda(ctx, 0x2000u, "ADDWFC", f, d); }
static void emit_addwf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x2400u, "ADDWF", f, d); }
static void emit_incf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x2800u, "INCF", f, d); }
static void emit_decfsz(Pic18EmitCtx *ctx, uint16_t f, uint8_t d) { emit_fda(ctx, 0x2C00u, "DECFSZ", f, d); }
static void emit_rrcf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x3000u, "RRCF", f, d); }
static void emit_rlcf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x3400u, "RLCF", f, d); }
static void emit_swapf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x3800u, "SWAPF", f, d); }
static void emit_movf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)   { emit_fda(ctx, 0x5000u, "MOVF", f, d); }
static void emit_subwfb(Pic18EmitCtx *ctx, uint16_t f, uint8_t d) { emit_fda(ctx, 0x5800u, "SUBWFB", f, d); }
static void emit_subwf(Pic18EmitCtx *ctx, uint16_t f, uint8_t d)  { emit_fda(ctx, 0x5C00u, "SUBWF", f, d); }

static void emit_bsf(Pic18EmitCtx *ctx, uint16_t f, uint8_t b)   { emit_bit(ctx, 0x8000u, "BSF", f, b); }
static void emit_bcf(Pic18EmitCtx *ctx, uint16_t f, uint8_t b)   { emit_bit(ctx, 0x9000u, "BCF", f, b); }
static void emit_btfss(Pic18EmitCtx *ctx, uint16_t f, uint8_t b) { emit_bit(ctx, 0xA000u, "BTFSS", f, b); }
static void emit_btfsc(Pic18EmitCtx *ctx, uint16_t f, uint8_t b) { emit_bit(ctx, 0xB000u, "BTFSC", f, b); }

static void emit_bcc_tgt(Pic18EmitCtx *ctx, Pic18Bcc cc, Pic18Tgt tgt) {
    if (ctx->out) {
        fprintf(ctx->out, "\t%s %sF%u_%c%u\n", PIC18_BCC_TBL[cc].mn,
                ctx->lp, ctx->cur_fn_idx, tgt.is_blk ? 'B' : 'L', tgt.id);
    } else {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, PIC18_BCC_TBL[cc].op);
        add_fixup(ctx, tgt.is_blk ? PIC18_FIX_BCC8_BLK : PIC18_FIX_BCC8_LOC,
                  pos, tgt.id, PIC18_BCC_TBL[cc].op);
    }
}

static void emit_bra_tgt(Pic18EmitCtx *ctx, Pic18Tgt tgt) {
    if (ctx->out) {
        fprintf(ctx->out, "\tBRA %sF%u_%c%u\n",
                ctx->lp, ctx->cur_fn_idx, tgt.is_blk ? 'B' : 'L', tgt.id);
    } else {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, 0xD000u);
        add_fixup(ctx, tgt.is_blk ? PIC18_FIX_BRA11_BLK : PIC18_FIX_BRA11_LOC,
                  pos, tgt.id, 0u);
    }
}

static void emit_goto_tgt(Pic18EmitCtx *ctx, Pic18Tgt tgt) {
    if (!tgt.is_blk) {
        emit_bra_tgt(ctx, tgt);
        return;
    }
    if (ctx->out) {
        fprintf(ctx->out, "\tGOTO %sF%u_B%u\n", ctx->lp, ctx->cur_fn_idx, tgt.id);
    } else {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, 0xEF00u);
        emit16(ctx, 0xF000u);
        add_fixup(ctx, PIC18_FIX_GOTO20_BLK, pos, tgt.id, 0u);
    }
}

static void emit_jmp_tgt(Pic18EmitCtx *ctx, Pic18Tgt tgt, bool use_bra) {
    if (use_bra) emit_bra_tgt(ctx, tgt);
    else         emit_goto_tgt(ctx, tgt);
}

static void emit_call_name(Pic18EmitCtx *ctx, const char *name) {
    if (ctx->out) {
        fputs("\tCALL ", ctx->out);
        pir_asm_emit_sym(ctx->out, ctx->target, name, NULL, pic18_needs_sym_quote);
        fputc('\n', ctx->out);
    } else {
        uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, name, false);
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, 0xEC00u);
        emit16(ctx, 0xF000u);
        pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_PIC18_CALL20, 0);
    }
}

static void emit_movlw_sym(Pic18EmitCtx *ctx, const char *name, int64_t off, bool hi) {
    if (ctx->out) {
        fprintf(ctx->out, "\tMOVLW %s(", hi ? "hi" : "lo");
        pir_asm_emit_sym(ctx->out, ctx->target, name, NULL, pic18_needs_sym_quote);
        if (off > 0)      fprintf(ctx->out, " + %" PRId64, off);
        else if (off < 0) fprintf(ctx->out, " - %" PRIu64, (uint64_t)0u - (uint64_t)off);
        fputs(")\n", ctx->out);
    } else {
        uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, name, false);
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, 0x0E00u);
        pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, hi ? R_PIC18_HI8 : R_PIC18_LO8, off);
    }
}

static void emit_movlw_jtbl(Pic18EmitCtx *ctx, uint32_t jtid, bool hi) {
    if (ctx->out) {
        fprintf(ctx->out, "\tMOVLW %s(%sJT%u_%u)\n", hi ? "hi" : "lo", ctx->lp, ctx->cur_fn_idx, jtid);
    } else {
        uint32_t jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : 0u;
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, 0x0E00u);
        pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, jt_sym, hi ? R_PIC18_HI8 : R_PIC18_LO8, 0);
    }
}

static void emit_irq_save_disable(Pic18EmitCtx *ctx) {
    emit_movff(ctx, PIC_SFR_INTCON, PIC_AT5);
    emit_bcf(ctx, PIC_SFR_INTCON, 7u);
}

static void emit_irq_restore(Pic18EmitCtx *ctx) {
    emit_btfsc(ctx, PIC_AT5, 7u);
    emit_bsf(ctx, PIC_SFR_INTCON, 7u);
}

/* =========================================================================
 * Code Generation Helpers
 * ========================================================================= */

static void emit_mov_pair(Pic18EmitCtx *ctx, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    emit_movff(ctx, rlo(s), rlo(d));
    if (w >= 2u) emit_movff(ctx, rhi(s), rhi(d));
}

static void emit_li_byte(Pic18EmitCtx *ctx, uint16_t dst, uint8_t v) {
    if (v == 0u)        emit_clrf(ctx, dst);
    else if (v == 0xFFu) emit_setf(ctx, dst);
    else { emit_movlw(ctx, v); emit_movwf(ctx, dst); }
}

static void emit_li_pair(Pic18EmitCtx *ctx, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(ctx, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u && lo != 0xFFu) emit_movwf(ctx, rhi(d));
        else                                     emit_li_byte(ctx, rhi(d), hi);
    }
}

static void emit_addi_byte(Pic18EmitCtx *ctx, uint16_t df, uint16_t sf, uint8_t imm) {
    if (imm == 0u) {
        if (df != sf) emit_movff(ctx, sf, df);
    } else if (imm == 1u) {
        if (df == sf) emit_incf(ctx, df, PIC_F);
        else { emit_incf(ctx, sf, PIC_W); emit_movwf(ctx, df); }
    } else if (imm == 0xFFu) {
        if (df == sf) emit_decf(ctx, df, PIC_F);
        else { emit_decf(ctx, sf, PIC_W); emit_movwf(ctx, df); }
    } else {
        emit_movlw(ctx, imm);
        if (df == sf) emit_addwf(ctx, df, PIC_F);
        else { emit_addwf(ctx, sf, PIC_W); emit_movwf(ctx, df); }
    }
}

static void emit_addi(Pic18EmitCtx *ctx, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    uint8_t lo = (uint8_t)(k & 0xFFu);
    uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
    if (w == 1u) {
        emit_addi_byte(ctx, rlo(d), rlo(s), lo);
        return;
    }
    if (k == 0u) {
        emit_mov_pair(ctx, d, s, 2u);
        return;
    }
    if (k == 1u && d == s) {
        emit_incf(ctx, rlo(d), PIC_F);
        emit_btfsc(ctx, PIC_SFR_STATUS, 2u);
        emit_incf(ctx, rhi(d), PIC_F);
        return;
    }
    if (k == 0xFFFFu && d == s) {
        emit_movlw(ctx, 1u);
        emit_subwf(ctx, rlo(d), PIC_F);
        emit_btfss(ctx, PIC_SFR_STATUS, 0u);
        emit_decf(ctx, rhi(d), PIC_F);
        return;
    }
    if (lo == 0u) {
        if (d != s) emit_movff(ctx, rlo(s), rlo(d));
        emit_addi_byte(ctx, rhi(d), rhi(s), hi);
        return;
    }
    emit_movlw(ctx, lo);
    if (d == s) {
        emit_addwf(ctx, rlo(d), PIC_F);
        emit_movlw(ctx, hi);
        emit_addwfc(ctx, rhi(d), PIC_F);
    } else {
        emit_addwf(ctx, rlo(s), PIC_W);
        emit_movwf(ctx, rlo(d));
        emit_movlw(ctx, hi);
        emit_addwfc(ctx, rhi(s), PIC_W);
        emit_movwf(ctx, rhi(d));
    }
}

/* Load FSR0 = base + disp (16-bit). Never step via POSTINC0/POSTDEC0 when volatile! */
static void emit_load_fsr0(Pic18EmitCtx *ctx, MPReg base, int16_t disp, bool is_volatile) {
    if (ctx->fsr0.valid && ctx->fsr0.base == base) {
        int32_t delta = (int32_t)disp - (int32_t)ctx->fsr0.disp;
        if (delta == 0) {
            if (is_volatile) ctx->fsr0.was_volatile = true;
            return;
        }
        if (!is_volatile && !ctx->fsr0.was_volatile && delta >= -2 && delta <= 2) {
            uint16_t step = (delta > 0) ? PIC_SFR_POSTINC0 : PIC_SFR_POSTDEC0;
            int32_t n = (delta > 0) ? delta : -delta;
            for (int32_t i = 0; i < n; ++i) emit_movf(ctx, step, PIC_W);
            ctx->fsr0.disp = disp;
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
            emit_movlw(ctx, hi);
            emit_addwf(ctx, rhi(base), PIC_W);
            emit_movwf(ctx, PIC_SFR_FSR0H);
        } else {
            emit_movlw(ctx, lo);
            emit_addwf(ctx, rlo(base), PIC_W);
            emit_movwf(ctx, PIC_SFR_FSR0L);
            emit_movlw(ctx, hi);
            emit_addwfc(ctx, rhi(base), PIC_W);
            emit_movwf(ctx, PIC_SFR_FSR0H);
        }
    }
    ctx->fsr0.valid        = true;
    ctx->fsr0.was_volatile = is_volatile;
    ctx->fsr0.base         = base;
    ctx->fsr0.disp         = disp;
}

static void emit_load(Pic18EmitCtx *ctx, MPReg dst, MPReg base, int16_t disp,
                      uint8_t w, bool is_volatile) {
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        uint16_t pw   = (base == PIC_SP) ? PIC_SFR_PLUSW1 : PIC_SFR_PLUSW2;
        uint16_t indf = (base == PIC_SP) ? PIC_SFR_INDF1  : PIC_SFR_INDF2;
        if (disp == 0) {
            if (w == 1u) {
                emit_movff(ctx, indf, rlo(dst));
            } else {
                emit_movf(ctx, indf, PIC_W);
                emit_movwf(ctx, rlo(dst));
                emit_movlw(ctx, 1u);
                emit_movf(ctx, pw, PIC_W);
                emit_movwf(ctx, rhi(dst));
            }
            pic_fsr0_invalidate_reg(&ctx->fsr0, dst);
            return;
        }
        emit_movlw(ctx, (uint8_t)(int8_t)disp);
        emit_movf(ctx, pw, PIC_W);
        emit_movwf(ctx, rlo(dst));
        if (w >= 2u) {
            emit_movlw(ctx, (uint8_t)(int8_t)(disp + 1));
            emit_movf(ctx, pw, PIC_W);
            emit_movwf(ctx, rhi(dst));
        }
        pic_fsr0_invalidate_reg(&ctx->fsr0, dst);
        return;
    }
    if (ctx->fsr0.valid && ctx->fsr0.base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0.disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            emit_movlw(ctx, (uint8_t)(int8_t)rel);
            emit_movf(ctx, PIC_SFR_PLUSW0, PIC_W);
            emit_movwf(ctx, rlo(dst));
            if (w >= 2u) {
                emit_movlw(ctx, (uint8_t)(int8_t)(rel + 1));
                emit_movf(ctx, PIC_SFR_PLUSW0, PIC_W);
                emit_movwf(ctx, rhi(dst));
            }
            pic_fsr0_invalidate_reg(&ctx->fsr0, dst);
            return;
        }
    }
    emit_load_fsr0(ctx, base, disp, is_volatile);
    if (w == 1u) {
        emit_movff(ctx, PIC_SFR_INDF0, rlo(dst));
    } else {
        emit_movff(ctx, PIC_SFR_POSTINC0, rlo(dst));
        emit_movff(ctx, PIC_SFR_INDF0, rhi(dst));
        ctx->fsr0.disp = (int16_t)(ctx->fsr0.disp + 1);
    }
    pic_fsr0_invalidate_reg(&ctx->fsr0, dst);
}

static void emit_store(Pic18EmitCtx *ctx, MPReg src, MPReg base, int16_t disp,
                       uint8_t w, bool is_volatile) {
    if ((base == PIC_SP || base == PIC_FP) &&
        disp >= -128 && disp <= (w == 1u ? 127 : 126)) {
        uint16_t pw   = (base == PIC_SP) ? PIC_SFR_PLUSW1 : PIC_SFR_PLUSW2;
        uint16_t indf = (base == PIC_SP) ? PIC_SFR_INDF1  : PIC_SFR_INDF2;
        if (disp == 0) {
            emit_movff(ctx, rlo(src), indf);
            if (w >= 2u) {
                emit_movlw(ctx, 1u);
                emit_movff(ctx, rhi(src), pw);
            }
            return;
        }
        emit_movlw(ctx, (uint8_t)(int8_t)disp);
        emit_movff(ctx, rlo(src), pw);
        if (w >= 2u) {
            emit_movlw(ctx, (uint8_t)(int8_t)(disp + 1));
            emit_movff(ctx, rhi(src), pw);
        }
        return;
    }
    if (ctx->fsr0.valid && ctx->fsr0.base == base) {
        int32_t rel = (int32_t)disp - (int32_t)ctx->fsr0.disp;
        if ((rel < -2 || rel > 2) && rel >= -128 && rel <= (w == 1u ? 127 : 126)) {
            emit_movlw(ctx, (uint8_t)(int8_t)rel);
            emit_movff(ctx, rlo(src), PIC_SFR_PLUSW0);
            if (w >= 2u) {
                emit_movlw(ctx, (uint8_t)(int8_t)(rel + 1));
                emit_movff(ctx, rhi(src), PIC_SFR_PLUSW0);
            }
            return;
        }
    }
    emit_load_fsr0(ctx, base, disp, is_volatile);
    if (w == 1u) {
        emit_movff(ctx, rlo(src), PIC_SFR_INDF0);
    } else {
        emit_movff(ctx, rlo(src), PIC_SFR_POSTINC0);
        emit_movff(ctx, rhi(src), PIC_SFR_INDF0);
        ctx->fsr0.disp = (int16_t)(ctx->fsr0.disp + 1);
    }
}

static void emit_mul_imm8(Pic18EmitCtx *ctx, MPReg d, MPReg a, uint8_t k, uint8_t w) {
    if (w == 1u) {
        emit_movf(ctx, rlo(a), PIC_W);
        emit_mullw(ctx, k);
        emit_movff(ctx, PIC_SFR_PRODL, rlo(d));
        return;
    }
    bool alias  = (d == a);
    uint16_t tl = alias ? PIC_AT0 : rlo(d);
    uint16_t th = alias ? PIC_AT1 : rhi(d);
    emit_movf(ctx, rlo(a), PIC_W);
    emit_mullw(ctx, k);
    emit_movff(ctx, PIC_SFR_PRODL, tl);
    emit_movff(ctx, PIC_SFR_PRODH, th);
    emit_movf(ctx, rhi(a), PIC_W);
    emit_mullw(ctx, k);
    emit_movf(ctx, PIC_SFR_PRODL, PIC_W);
    emit_addwf(ctx, th, PIC_F);
    if (alias) {
        emit_movff(ctx, PIC_AT0, rlo(d));
        emit_movff(ctx, PIC_AT1, rhi(d));
    }
}

static void emit_mul(Pic18EmitCtx *ctx, MPReg d, MPReg a, MPReg b, uint8_t w) {
    if (w == 1u) {
        emit_movf(ctx, rlo(a), PIC_W);
        emit_mulwf(ctx, rlo(b));
        emit_movff(ctx, PIC_SFR_PRODL, rlo(d));
        return;
    }
    bool alias  = (d == a || d == b);
    uint16_t tl = alias ? PIC_AT0 : rlo(d);
    uint16_t th = alias ? PIC_AT1 : rhi(d);
    emit_movf(ctx, rlo(a), PIC_W);
    emit_mulwf(ctx, rlo(b));
    emit_movff(ctx, PIC_SFR_PRODL, tl);
    emit_movff(ctx, PIC_SFR_PRODH, th);
    emit_mulwf(ctx, rhi(b));
    emit_movf(ctx, PIC_SFR_PRODL, PIC_W);
    emit_addwf(ctx, th, PIC_F);
    emit_movf(ctx, rhi(a), PIC_W);
    emit_mulwf(ctx, rlo(b));
    emit_movf(ctx, PIC_SFR_PRODL, PIC_W);
    emit_addwf(ctx, th, PIC_F);
    if (alias) {
        emit_movff(ctx, PIC_AT0, rlo(d));
        emit_movff(ctx, PIC_AT1, rhi(d));
    }
}

static void emit_mul_wide(Pic18EmitCtx *ctx, MPReg rlo_r, MPReg rhi_r,
                          MPReg a, MPReg b, bool is_signed) {
    bool direct = (rlo_r != a && rlo_r != b && rhi_r != a && rhi_r != b && rlo_r != rhi_r);
    uint16_t p0 = direct ? rlo(rlo_r) : PIC_AT0;
    uint16_t p1 = direct ? rhi(rlo_r) : PIC_AT1;
    uint16_t p2 = direct ? rlo(rhi_r) : PIC_AT2;
    uint16_t p3 = direct ? rhi(rhi_r) : PIC_AT3;

    emit_movf(ctx, rlo(a), PIC_W);
    emit_mulwf(ctx, rlo(b));
    emit_movff(ctx, PIC_SFR_PRODL, p0);
    emit_movff(ctx, PIC_SFR_PRODH, p1);
    emit_movf(ctx, rhi(a), PIC_W);
    emit_mulwf(ctx, rhi(b));
    emit_movff(ctx, PIC_SFR_PRODL, p2);
    emit_movff(ctx, PIC_SFR_PRODH, p3);
    /* WREG still holds aH across MOVFF! */
    emit_mulwf(ctx, rlo(b));
    emit_movf(ctx, PIC_SFR_PRODL, PIC_W);
    emit_addwf(ctx, p1, PIC_F);
    emit_movf(ctx, PIC_SFR_PRODH, PIC_W);
    emit_addwfc(ctx, p2, PIC_F);
    emit_btfsc(ctx, PIC_SFR_STATUS, 0u);
    emit_incf(ctx, p3, PIC_F);

    emit_movf(ctx, rlo(a), PIC_W);
    emit_mulwf(ctx, rhi(b));
    emit_movf(ctx, PIC_SFR_PRODL, PIC_W);
    emit_addwf(ctx, p1, PIC_F);
    emit_movf(ctx, PIC_SFR_PRODH, PIC_W);
    emit_addwfc(ctx, p2, PIC_F);
    emit_btfsc(ctx, PIC_SFR_STATUS, 0u);
    emit_incf(ctx, p3, PIC_F);

    if (is_signed) {
        uint32_t s1 = new_local(ctx);
        uint32_t s2 = new_local(ctx);
        emit_btfss(ctx, rhi(a), 7u);
        emit_bra_tgt(ctx, tgt_loc(s1));
        emit_movf(ctx, rlo(b), PIC_W);
        emit_subwf(ctx, p2, PIC_F);
        emit_movf(ctx, rhi(b), PIC_W);
        emit_subwfb(ctx, p3, PIC_F);
        bind_local(ctx, s1);

        emit_btfss(ctx, rhi(b), 7u);
        emit_bra_tgt(ctx, tgt_loc(s2));
        emit_movf(ctx, rlo(a), PIC_W);
        emit_subwf(ctx, p2, PIC_F);
        emit_movf(ctx, rhi(a), PIC_W);
        emit_subwfb(ctx, p3, PIC_F);
        bind_local(ctx, s2);
    }
    if (!direct) {
        emit_movff(ctx, PIC_AT0, rlo(rlo_r));
        emit_movff(ctx, PIC_AT1, rhi(rlo_r));
        emit_movff(ctx, PIC_AT2, rlo(rhi_r));
        emit_movff(ctx, PIC_AT3, rhi(rhi_r));
    }
}

static void emit_cond_jump(Pic18EmitCtx *ctx, Pic18Bcc cc_t, Pic18Bcc cc_f,
                           Pic18Tgt tgt, bool short_br, bool use_bra) {
    if (short_br) {
        emit_bcc_tgt(ctx, cc_t, tgt);
    } else {
        uint32_t sk = new_local(ctx);
        emit_bcc_tgt(ctx, cc_f, tgt_loc(sk));
        emit_jmp_tgt(ctx, tgt, use_bra);
        bind_local(ctx, sk);
    }
}

static void emit_br_cmp(Pic18EmitCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                        MCond cc, uint8_t w, Pic18Tgt tgt, bool short_br, bool use_bra) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = is_imm ? (uint16_t)rhs_op->u.imm : 0u;
    MPReg rhs    = is_imm ? PIC_R0 : rhs_op->u.preg;

    if (is_imm) {
        PirCmpImmKind k = pir_asm_norm_cmp_imm16(cc, w, imm, &cc, &imm);
        if (k == PIR_CMP_ALWAYS_FALSE) return;
        if (k == PIR_CMP_ALWAYS_TRUE) {
            emit_jmp_tgt(ctx, tgt, use_bra);
            return;
        }
    } else if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
        MPReg t = lhs; lhs = rhs; rhs = t;
        cc = pir_cond_swap(cc);
    }

    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        uint16_t msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        if (cc == MCOND_LT) emit_btfsc(ctx, msb, 7u);
        else                emit_btfss(ctx, msb, 7u);
        emit_jmp_tgt(ctx, tgt, use_bra);
        return;
    }

    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) {
            emit_movf(ctx, rlo(lhs), PIC_F);
        } else {
            emit_movf(ctx, rlo(lhs), PIC_W);
            emit_iorwf(ctx, rhi(lhs), PIC_W);
        }
        emit_cond_jump(ctx,
                       (cc == MCOND_EQ) ? PIC18_CC_BZ  : PIC18_CC_BNZ,
                       (cc == MCOND_EQ) ? PIC18_CC_BNZ : PIC18_CC_BZ,
                       tgt, short_br, use_bra);
        return;
    }

    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) emit_movlw(ctx, (uint8_t)(imm & 0xFFu));
            else        emit_movf(ctx, rlo(rhs), PIC_W);
            emit_xorwf(ctx, rlo(lhs), PIC_W);
            emit_cond_jump(ctx,
                           (cc == MCOND_EQ) ? PIC18_CC_BZ  : PIC18_CC_BNZ,
                           (cc == MCOND_EQ) ? PIC18_CC_BNZ : PIC18_CC_BZ,
                           tgt, short_br, use_bra);
            return;
        }
        if (cc == MCOND_EQ) {
            uint32_t sk = new_local(ctx);
            if (is_imm) emit_movlw(ctx, (uint8_t)(imm & 0xFFu));
            else        emit_movf(ctx, rlo(rhs), PIC_W);
            emit_cpfseq(ctx, rlo(lhs));
            emit_bra_tgt(ctx, tgt_loc(sk));
            if (is_imm) emit_movlw(ctx, (uint8_t)((imm >> 8u) & 0xFFu));
            else        emit_movf(ctx, rhi(rhs), PIC_W);
            emit_cpfseq(ctx, rhi(lhs));
            emit_bra_tgt(ctx, tgt_loc(sk));
            emit_jmp_tgt(ctx, tgt, use_bra);
            bind_local(ctx, sk);
        } else if (use_bra) {
            if (is_imm) emit_movlw(ctx, (uint8_t)(imm & 0xFFu));
            else        emit_movf(ctx, rlo(rhs), PIC_W);
            emit_cpfseq(ctx, rlo(lhs));
            emit_bra_tgt(ctx, tgt);
            if (is_imm) emit_movlw(ctx, (uint8_t)((imm >> 8u) & 0xFFu));
            else        emit_movf(ctx, rhi(rhs), PIC_W);
            emit_cpfseq(ctx, rhi(lhs));
            emit_bra_tgt(ctx, tgt);
        } else {
            uint32_t sk  = new_local(ctx);
            uint32_t hit = new_local(ctx);
            if (is_imm) emit_movlw(ctx, (uint8_t)(imm & 0xFFu));
            else        emit_movf(ctx, rlo(rhs), PIC_W);
            emit_cpfseq(ctx, rlo(lhs));
            emit_bra_tgt(ctx, tgt_loc(hit));
            if (is_imm) emit_movlw(ctx, (uint8_t)((imm >> 8u) & 0xFFu));
            else        emit_movf(ctx, rhi(rhs), PIC_W);
            emit_cpfseq(ctx, rhi(lhs));
            emit_bra_tgt(ctx, tgt_loc(hit));
            emit_bra_tgt(ctx, tgt_loc(sk));
            bind_local(ctx, hit);
            emit_goto_tgt(ctx, tgt);
            bind_local(ctx, sk);
        }
        return;
    }

    if (is_imm) emit_movlw(ctx, (uint8_t)(imm & 0xFFu));
    else        emit_movf(ctx, rlo(rhs), PIC_W);
    emit_subwf(ctx, rlo(lhs), PIC_W);
    if (w >= 2u) {
        if (is_imm) emit_movlw(ctx, (uint8_t)((imm >> 8u) & 0xFFu));
        else        emit_movf(ctx, rhi(rhs), PIC_W);
        emit_subwfb(ctx, rhi(lhs), PIC_W);
    }

    if (cc == MCOND_CC) {
        emit_cond_jump(ctx, PIC18_CC_BNC, PIC18_CC_BC, tgt, short_br, use_bra);
    } else if (cc == MCOND_CS) {
        emit_cond_jump(ctx, PIC18_CC_BC, PIC18_CC_BNC, tgt, short_br, use_bra);
    } else {
        emit_btfsc(ctx, PIC_SFR_STATUS, 3u);
        emit_xorlw(ctx, 128u);
        if (cc == MCOND_LT) emit_cond_jump(ctx, PIC18_CC_BN,  PIC18_CC_BNN, tgt, short_br, use_bra);
        else                emit_cond_jump(ctx, PIC18_CC_BNN, PIC18_CC_BN,  tgt, short_br, use_bra);
    }
}

static void emit_shli(Pic18EmitCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh >= 4u) {
            emit_swapf(ctx, rlo(s), PIC_W);
            emit_andlw(ctx, 240u);
            emit_movwf(ctx, rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) {
                emit_bcf(ctx, PIC_SFR_STATUS, 0u);
                emit_rlcf(ctx, rlo(d), PIC_F);
            }
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rlcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit_swapf(ctx, rlo(s), PIC_W);
        emit_andlw(ctx, 240u);
        emit_movwf(ctx, rhi(d));
        emit_clrf(ctx, rlo(d));
        for (uint32_t i = 12u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rlcf(ctx, rhi(d), PIC_F);
        }
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rlo(s), rhi(d));
        emit_clrf(ctx, rlo(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rlcf(ctx, rhi(d), PIC_F);
        }
        return;
    }
    if (sh == 7u) {
        emit_rrcf(ctx, rhi(s), PIC_W);
        emit_movff(ctx, rlo(s), rhi(d));
        emit_clrf(ctx, rlo(d));
        emit_rrcf(ctx, rhi(d), PIC_F);
        emit_rrcf(ctx, rlo(d), PIC_F);
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit_bcf(ctx, PIC_SFR_STATUS, 0u);
        emit_rlcf(ctx, rlo(d), PIC_F);
        emit_rlcf(ctx, rhi(d), PIC_F);
    }
}

static void emit_shri(Pic18EmitCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        if (sh >= 4u) {
            emit_swapf(ctx, rlo(s), PIC_W);
            emit_andlw(ctx, 15u);
            emit_movwf(ctx, rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) {
                emit_bcf(ctx, PIC_SFR_STATUS, 0u);
                emit_rrcf(ctx, rlo(d), PIC_F);
            }
            return;
        }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rrcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh >= 12u) {
        emit_swapf(ctx, rhi(s), PIC_W);
        emit_andlw(ctx, 15u);
        emit_movwf(ctx, rlo(d));
        emit_clrf(ctx, rhi(d));
        for (uint32_t i = 12u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rrcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rhi(s), rlo(d));
        emit_clrf(ctx, rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rrcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit_bcf(ctx, PIC_SFR_STATUS, 0u);
        emit_rrcf(ctx, rhi(d), PIC_F);
        emit_rrcf(ctx, rlo(d), PIC_F);
    }
}

static void emit_sari(Pic18EmitCtx *ctx, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(ctx, d, s, 1u); return; }
        emit_mov_pair(ctx, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) {
            emit_rlcf(ctx, rlo(d), PIC_W);
            emit_rrcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(ctx, d, s, 2u); return; }
    if (sh == 15u) {
        emit_clrf(ctx, rlo(d));
        emit_btfsc(ctx, rhi(s), 7u);
        emit_setf(ctx, rlo(d));
        emit_movff(ctx, rlo(d), rhi(d));
        return;
    }
    if (sh >= 8u) {
        emit_movff(ctx, rhi(s), rlo(d));
        emit_clrf(ctx, rhi(d));
        emit_btfsc(ctx, rlo(d), 7u);
        emit_setf(ctx, rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) {
            emit_rlcf(ctx, rlo(d), PIC_W);
            emit_rrcf(ctx, rlo(d), PIC_F);
        }
        return;
    }
    emit_mov_pair(ctx, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) {
        emit_rlcf(ctx, rhi(d), PIC_W);
        emit_rrcf(ctx, rhi(d), PIC_F);
        emit_rrcf(ctx, rlo(d), PIC_F);
    }
}

static void emit_var_shift(Pic18EmitCtx *ctx, MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint32_t loop = new_local(ctx);
    uint32_t done = new_local(ctx);
    uint8_t mask  = (w == 1u) ? 7u : 15u;
    emit_movf(ctx, rlo(cnt), PIC_W);
    emit_andlw(ctx, mask);
    emit_movwf(ctx, PIC_AT0);
    emit_mov_pair(ctx, d, a, w);

    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        uint32_t no8 = new_local(ctx);
        emit_btfss(ctx, PIC_AT0, 3u);
        emit_bra_tgt(ctx, tgt_loc(no8));
        if (op == MI_AVR_SHL) {
            emit_movff(ctx, rlo(d), rhi(d));
            emit_clrf(ctx, rlo(d));
        } else {
            emit_movff(ctx, rhi(d), rlo(d));
            emit_clrf(ctx, rhi(d));
        }
        emit_bcf(ctx, PIC_AT0, 3u);
        bind_local(ctx, no8);
    }

    emit_movf(ctx, PIC_AT0, PIC_F);
    emit_bcc_tgt(ctx, PIC18_CC_BZ, tgt_loc(done));
    bind_local(ctx, loop);
    if (op == MI_AVR_SHL) {
        emit_bcf(ctx, PIC_SFR_STATUS, 0u);
        emit_rlcf(ctx, rlo(d), PIC_F);
        if (w >= 2u) emit_rlcf(ctx, rhi(d), PIC_F);
    } else if (op == MI_AVR_SHR) {
        emit_bcf(ctx, PIC_SFR_STATUS, 0u);
        if (w >= 2u) emit_rrcf(ctx, rhi(d), PIC_F);
        emit_rrcf(ctx, rlo(d), PIC_F);
    } else {
        uint16_t top = (w == 1u) ? rlo(d) : rhi(d);
        emit_rlcf(ctx, top, PIC_W);
        if (w >= 2u) emit_rrcf(ctx, rhi(d), PIC_F);
        emit_rrcf(ctx, rlo(d), PIC_F);
    }
    emit_decfsz(ctx, PIC_AT0, PIC_F);
    emit_bra_tgt(ctx, tgt_loc(loop));
    bind_local(ctx, done);
}

static void emit_bitop_imm_byte(Pic18EmitCtx *ctx, MOpcode op, uint16_t base, const char *mn,
                                uint16_t df, uint16_t sf, uint8_t k, bool same) {
    if (op == MI_AVR_ANDI && k == 0u) {
        emit_clrf(ctx, df);
    } else if ((op == MI_AVR_ANDI && k == 0xFFu) ||
               (op == MI_AVR_ORI  && k == 0u) ||
               (op == MI_AVR_XORI && k == 0u)) {
        if (!same) emit_movff(ctx, sf, df);
    } else if (op == MI_AVR_ORI && k == 0xFFu) {
        emit_setf(ctx, df);
    } else if (op == MI_AVR_XORI && k == 0xFFu) {
        if (same) emit_comf(ctx, df, PIC_F);
        else { emit_comf(ctx, sf, PIC_W); emit_movwf(ctx, df); }
    } else {
        emit_movlw(ctx, k);
        if (same) emit_fda(ctx, base, mn, df, PIC_F);
        else { emit_fda(ctx, base, mn, sf, PIC_W); emit_movwf(ctx, df); }
    }
}

/* =========================================================================
 * MIR Instruction Emitter
 * ========================================================================= */

static void emit_inst(Pic18EmitCtx *ctx, const MFunc *mf, const MInst *ins) {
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
            emit_movlw_sym(ctx, sym->u.sym.name, sym->u.sym.offset, false);
            emit_movwf(ctx, rlo(d));
            emit_movlw_sym(ctx, sym->u.sym.name, sym->u.sym.offset, true);
            emit_movwf(ctx, rhi(d));
            return;
        }

        case MI_AVR_LD:
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                      (int16_t)ins->ops[2].u.imm, w, ins->is_volatile);
            return;

        case MI_AVR_ST:
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg,
                       (int16_t)ins->ops[2].u.imm, w, ins->is_volatile);
            return;

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            emit_movf(ctx, PIC_SFR_POSTDEC1, PIC_W);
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
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                emit_movf(ctx, rlo(other), PIC_W);
                emit_addwf(ctx, rlo(d), PIC_F);
                if (w >= 2u) {
                    emit_movf(ctx, rhi(other), PIC_W);
                    emit_addwfc(ctx, rhi(d), PIC_F);
                }
            } else {
                emit_movf(ctx, rlo(b), PIC_W);
                emit_addwf(ctx, rlo(a), PIC_W);
                emit_movwf(ctx, rlo(d));
                if (w >= 2u) {
                    emit_movf(ctx, rhi(b), PIC_W);
                    emit_addwfc(ctx, rhi(a), PIC_W);
                    emit_movwf(ctx, rhi(d));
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
                emit_movf(ctx, rlo(b), PIC_W);
                emit_subwf(ctx, rlo(d), PIC_F);
                if (w >= 2u) {
                    emit_movf(ctx, rhi(b), PIC_W);
                    emit_subwfb(ctx, rhi(d), PIC_F);
                }
            } else {
                emit_movf(ctx, rlo(b), PIC_W);
                emit_subwf(ctx, rlo(a), PIC_W);
                emit_movwf(ctx, rlo(d));
                if (w >= 2u) {
                    emit_movf(ctx, rhi(b), PIC_W);
                    emit_subwfb(ctx, rhi(a), PIC_W);
                    emit_movwf(ctx, rhi(d));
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
            uint16_t base  = (ins->op == MI_AVR_AND) ? 0x1400u : (ins->op == MI_AVR_OR) ? 0x1000u : 0x1800u;
            const char *mn = (ins->op == MI_AVR_AND) ? "ANDWF" : (ins->op == MI_AVR_OR) ? "IORWF" : "XORWF";
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                emit_movf(ctx, rlo(other), PIC_W);
                emit_fda(ctx, base, mn, rlo(d), PIC_F);
                if (w >= 2u) {
                    emit_movf(ctx, rhi(other), PIC_W);
                    emit_fda(ctx, base, mn, rhi(d), PIC_F);
                }
            } else {
                emit_movf(ctx, rlo(b), PIC_W);
                emit_fda(ctx, base, mn, rlo(a), PIC_W);
                emit_movwf(ctx, rlo(d));
                if (w >= 2u) {
                    emit_movf(ctx, rhi(b), PIC_W);
                    emit_fda(ctx, base, mn, rhi(a), PIC_W);
                    emit_movwf(ctx, rhi(d));
                }
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t k = (uint16_t)ins->ops[2].u.imm;
            uint16_t base  = (ins->op == MI_AVR_ANDI) ? 0x1400u : (ins->op == MI_AVR_ORI) ? 0x1000u : 0x1800u;
            const char *mn = (ins->op == MI_AVR_ANDI) ? "ANDWF" : (ins->op == MI_AVR_ORI) ? "IORWF" : "XORWF";
            emit_bitop_imm_byte(ctx, ins->op, base, mn, rlo(d), rlo(s), (uint8_t)(k & 0xFFu), d == s);
            if (w >= 2u) {
                emit_bitop_imm_byte(ctx, ins->op, base, mn, rhi(d), rhi(s), (uint8_t)((k >> 8u) & 0xFFu), d == s);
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
            emit_clrf(ctx, rhi(d));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_movff(ctx, rlo(s), rlo(d));
            emit_clrf(ctx, rhi(d));
            emit_btfsc(ctx, rlo(d), 7u);
            emit_setf(ctx, rhi(d));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MCond cc  = ins->ops[3].u.cond;
            bool rhs_is_imm = (ins->ops[2].kind == MOP_IMM);
            bool disjoint   = (d != lhs) && (rhs_is_imm || d != ins->ops[2].u.preg);
            if (disjoint) {
                uint32_t e_lbl = new_local(ctx);
                emit_clrf(ctx, rlo(d));
                emit_clrf(ctx, rhi(d));
                emit_br_cmp(ctx, lhs, &ins->ops[2], pir_asm_invert_cond(cc), w, tgt_loc(e_lbl), true, true);
                emit_incf(ctx, rlo(d), PIC_F);
                bind_local(ctx, e_lbl);
            } else {
                uint32_t t_lbl = new_local(ctx);
                uint32_t e_lbl = new_local(ctx);
                emit_br_cmp(ctx, lhs, &ins->ops[2], cc, w, tgt_loc(t_lbl), true, true);
                emit_clrf(ctx, rlo(d));
                emit_clrf(ctx, rhi(d));
                emit_bra_tgt(ctx, tgt_loc(e_lbl));
                bind_local(ctx, t_lbl);
                emit_movlw(ctx, 1u);
                emit_movwf(ctx, rlo(d));
                emit_clrf(ctx, rhi(d));
                bind_local(ctx, e_lbl);
            }
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (tv == fv) {
                emit_mov_pair(ctx, d, tv, w);
                return;
            }
            if (d == fv) {
                uint32_t e_lbl = new_local(ctx);
                emit_movf(ctx, rlo(cond), PIC_F);
                emit_bcc_tgt(ctx, PIC18_CC_BZ, tgt_loc(e_lbl));
                emit_mov_pair(ctx, d, tv, w);
                bind_local(ctx, e_lbl);
                return;
            }
            if (d == tv) {
                uint32_t e_lbl = new_local(ctx);
                emit_movf(ctx, rlo(cond), PIC_F);
                emit_bcc_tgt(ctx, PIC18_CC_BNZ, tgt_loc(e_lbl));
                emit_mov_pair(ctx, d, fv, w);
                bind_local(ctx, e_lbl);
                return;
            }
            uint32_t f_lbl = new_local(ctx);
            uint32_t e_lbl = new_local(ctx);
            emit_movf(ctx, rlo(cond), PIC_F);
            emit_bcc_tgt(ctx, PIC18_CC_BZ, tgt_loc(f_lbl));
            emit_mov_pair(ctx, d, tv, w);
            emit_bra_tgt(ctx, tgt_loc(e_lbl));
            bind_local(ctx, f_lbl);
            emit_mov_pair(ctx, d, fv, w);
            bind_local(ctx, e_lbl);
            return;
        }

        case MI_AVR_ATOMIC_LD:
            emit_irq_save_disable(ctx);
            emit_load(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w, true);
            emit_irq_restore(ctx);
            return;

        case MI_AVR_ATOMIC_ST:
            emit_irq_save_disable(ctx);
            emit_store(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w, true);
            emit_irq_restore(ctx);
            return;

        case MI_AVR_ATOMIC_RMW: {
            pic_fsr0_invalidate_all(&ctx->fsr0);
            emit_irq_save_disable(ctx);
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit_load_fsr0(ctx, ptr, 0, true);
            if (w == 1u) {
                emit_movff(ctx, PIC_SFR_INDF0, PIC_AT0);
            } else {
                emit_movff(ctx, PIC_SFR_POSTINC0, PIC_AT0);
                emit_movff(ctx, PIC_SFR_INDF0, PIC_AT1);
            }
            switch (rop) {
                case PIR_RMW_XCHG:
                    emit_movff(ctx, rlo(val), PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, rhi(val), PIC_AT3);
                    break;
                case PIR_RMW_ADD:
                    emit_movf(ctx, rlo(val), PIC_W); emit_addwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_addwfc(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); }
                    break;
                case PIR_RMW_SUB:
                    emit_movf(ctx, rlo(val), PIC_W); emit_subwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_subwfb(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); }
                    break;
                case PIR_RMW_AND:
                    emit_movf(ctx, rlo(val), PIC_W); emit_andwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_andwf(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); }
                    break;
                case PIR_RMW_OR:
                    emit_movf(ctx, rlo(val), PIC_W); emit_iorwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_iorwf(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); }
                    break;
                case PIR_RMW_XOR:
                    emit_movf(ctx, rlo(val), PIC_W); emit_xorwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_xorwf(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); }
                    break;
                case PIR_RMW_NAND:
                    emit_movf(ctx, rlo(val), PIC_W); emit_andwf(ctx, PIC_AT0, PIC_W); emit_movwf(ctx, PIC_AT2); emit_comf(ctx, PIC_AT2, PIC_F);
                    if (w >= 2u) { emit_movf(ctx, rhi(val), PIC_W); emit_andwf(ctx, PIC_AT1, PIC_W); emit_movwf(ctx, PIC_AT3); emit_comf(ctx, PIC_AT3, PIC_F); }
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    bool is_s   = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                    bool is_min = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                    uint32_t take_val = new_local(ctx);
                    uint32_t done_mm  = new_local(ctx);
                    emit_movf(ctx, rlo(val), PIC_W);
                    emit_subwf(ctx, PIC_AT0, PIC_W);
                    if (w >= 2u) {
                        emit_movf(ctx, rhi(val), PIC_W);
                        emit_subwfb(ctx, PIC_AT1, PIC_W);
                    }
                    Pic18Bcc bcc;
                    if (is_s) {
                        emit_btfsc(ctx, PIC_SFR_STATUS, 3u);
                        emit_xorlw(ctx, 128u);
                        bcc = is_min ? PIC18_CC_BNN : PIC18_CC_BN;
                    } else {
                        bcc = is_min ? PIC18_CC_BC : PIC18_CC_BNC;
                    }
                    emit_bcc_tgt(ctx, bcc, tgt_loc(take_val));
                    emit_movff(ctx, PIC_AT0, PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, PIC_AT1, PIC_AT3);
                    emit_bra_tgt(ctx, tgt_loc(done_mm));
                    bind_local(ctx, take_val);
                    emit_movff(ctx, rlo(val), PIC_AT2);
                    if (w >= 2u) emit_movff(ctx, rhi(val), PIC_AT3);
                    bind_local(ctx, done_mm);
                    break;
                }
            }
            pic_fsr0_invalidate_all(&ctx->fsr0);
            emit_load_fsr0(ctx, ptr, 0, true);
            if (w == 1u) {
                emit_movff(ctx, PIC_AT2, PIC_SFR_INDF0);
                emit_movff(ctx, PIC_AT0, rlo(d));
            } else {
                emit_movff(ctx, PIC_AT2, PIC_SFR_POSTINC0);
                emit_movff(ctx, PIC_AT3, PIC_SFR_INDF0);
                emit_movff(ctx, PIC_AT0, rlo(d));
                emit_movff(ctx, PIC_AT1, rhi(d));
            }
            pic_fsr0_invalidate_all(&ctx->fsr0);
            emit_irq_restore(ctx);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            pic_fsr0_invalidate_all(&ctx->fsr0);
            emit_irq_save_disable(ctx);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t neq = new_local(ctx);
            uint32_t end = new_local(ctx);
            emit_load_fsr0(ctx, ptr, 0, true);
            if (w == 1u) {
                emit_movff(ctx, PIC_SFR_INDF0, rlo(d_old));
                emit_clrf(ctx, rhi(d_old));
                emit_movf(ctx, rlo(exp), PIC_W);
                emit_cpfseq(ctx, rlo(d_old));
                emit_bra_tgt(ctx, tgt_loc(neq));
                emit_movff(ctx, rlo(des), PIC_SFR_INDF0);
            } else {
                emit_movff(ctx, PIC_SFR_POSTINC0, rlo(d_old));
                emit_movff(ctx, PIC_SFR_INDF0, rhi(d_old));
                emit_movf(ctx, rlo(exp), PIC_W);
                emit_cpfseq(ctx, rlo(d_old));
                emit_bra_tgt(ctx, tgt_loc(neq));
                emit_movf(ctx, rhi(exp), PIC_W);
                emit_cpfseq(ctx, rhi(d_old));
                emit_bra_tgt(ctx, tgt_loc(neq));
                pic_fsr0_invalidate_all(&ctx->fsr0);
                emit_load_fsr0(ctx, ptr, 0, true);
                emit_movff(ctx, rlo(des), PIC_SFR_POSTINC0);
                emit_movff(ctx, rhi(des), PIC_SFR_INDF0);
            }
            emit_movlw(ctx, 1u);
            emit_movwf(ctx, rlo(d_ok));
            emit_clrf(ctx, rhi(d_ok));
            emit_bra_tgt(ctx, tgt_loc(end));
            bind_local(ctx, neq);
            emit_clrf(ctx, rlo(d_ok));
            emit_clrf(ctx, rhi(d_ok));
            bind_local(ctx, end);
            emit_irq_restore(ctx);
            pic_fsr0_invalidate_all(&ctx->fsr0);
            return;
        }

        case MI_AVR_JMP:
            emit_jmp_tgt(ctx, tgt_blk(redir_blk(ctx, ins->ops[0].u.block_id)), ctx->use_bra);
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            Pic18Tgt tgt = tgt_blk(redir_blk(ctx, ins->ops[1].u.block_id));
            if (w == 1u) {
                emit_movf(ctx, rlo(r), PIC_F);
            } else {
                emit_movf(ctx, rlo(r), PIC_W);
                emit_iorwf(ctx, rhi(r), PIC_W);
            }
            emit_cond_jump(ctx,
                           (ins->op == MI_AVR_BR_NZ) ? PIC18_CC_BNZ : PIC18_CC_BZ,
                           (ins->op == MI_AVR_BR_NZ) ? PIC18_CC_BZ  : PIC18_CC_BNZ,
                           tgt, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            Pic18Tgt tgt = tgt_blk(redir_blk(ctx, ins->ops[3].u.block_id));
            emit_br_cmp(ctx, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond,
                        w, tgt, ctx->use_short_br, ctx->use_bra);
            return;
        }

        case MI_AVR_CALL:
            emit_call_name(ctx, ins->ops[0].u.sym.name);
            return;

        case MI_AVR_ICALL: {
            MPReg fn = ins->ops[0].u.preg;
            emit_movff(ctx, rlo(fn), PIC_AT0);
            emit_movff(ctx, rhi(fn), PIC_AT1);
            emit_call_name(ctx, "_pic18_icall");
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx     = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            Pic18Tgt def_tgt = tgt_blk(redir_blk(ctx, jt->default_blk));
            uint32_t in_r = new_local(ctx);

            emit_movlw(ctx, (uint8_t)(jt->num_entries & 0xFFu));
            emit_subwf(ctx, rlo(idx), PIC_W);
            emit_movlw(ctx, (uint8_t)((jt->num_entries >> 8u) & 0xFFu));
            emit_subwfb(ctx, rhi(idx), PIC_W);
            emit_bcc_tgt(ctx, PIC18_CC_BNC, tgt_loc(in_r));
            emit_goto_tgt(ctx, def_tgt);
            bind_local(ctx, in_r);

            emit_bcf(ctx, PIC_SFR_STATUS, 0u);
            emit_rlcf(ctx, rlo(idx), PIC_W);
            emit_movwf(ctx, PIC_AT0);
            emit_rlcf(ctx, rhi(idx), PIC_W);
            emit_movwf(ctx, PIC_AT1);

            emit_movlw_jtbl(ctx, jtid, false);
            emit_addwf(ctx, PIC_AT0, PIC_W);
            emit_movwf(ctx, PIC_SFR_FSR0L);
            emit_movlw_jtbl(ctx, jtid, true);
            emit_addwfc(ctx, PIC_AT1, PIC_W);
            emit_movwf(ctx, PIC_SFR_FSR0H);

            emit_movff(ctx, PIC_SFR_POSTINC0, PIC_AT0);
            emit_movff(ctx, PIC_SFR_INDF0, PIC_SFR_PCLATH);
            emit_movf(ctx, PIC_AT0, PIC_W);
            emit_movwf(ctx, PIC_SFR_PCL);
            return;
        }

        case MI_AVR_RET:
            if (ctx->out) fputs("\tRETURN\n", ctx->out);
            else          emit16(ctx, 0x0012u);
            return;

        case MI_AVR_TRAP:
            if (ctx->out) fputs("\tTRAP\n", ctx->out);
            else          emit16(ctx, 0x00FFu);
            return;

        default:
            if (ctx->out) fprintf(ctx->out, "\t; unhandled MIR op %u\n\tTRAP\n", (unsigned)ins->op);
            else { emit16(ctx, 0x00FFu); ctx->encode_err = true; }
            return;
    }
}

/* =========================================================================
 * Object Branch Patching & Two-Mode Function / Module Drivers
 * ========================================================================= */

static bool patch_bcc(Pic18EmitCtx *ctx, uint64_t br_pos, uint16_t bcc_base, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -128 || disp > 127) return false;
    uint16_t w = (uint16_t)(bcc_base | ((uint32_t)(int32_t)disp & 0xFFu));
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, br_pos, w);
    return true;
}

static bool patch_bra(Pic18EmitCtx *ctx, uint64_t br_pos, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -1024 || disp > 1023) return false;
    uint16_t w = (uint16_t)(0xD000u | ((uint32_t)(int32_t)disp & 0x7FFu));
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, br_pos, w);
    return true;
}

static bool pic18_emit_blocks_pass(Pic18EmitCtx *ctx, const MFunc *mf,
                                   const bool *blk_skip, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        if (ctx->out) {
            if (b > 0u) fprintf(ctx->out, "%sF%u_B%u:\n", ctx->lp, mf->fn_index, b);
        } else {
            actual_blk_off[b] = cur_pos(ctx);
        }
        pic_fsr0_invalidate_all(&ctx->fsr0);

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;
        PirAsmTailPlan tail = pir_asm_plan_block_tail(blk, ctx->blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (tail.skip_last_jmp && j == tail.last_idx) continue;
            if (tail.invert_br && j == tail.prev_idx) {
                MInst inv = *ins;
                if (ins->op == MI_AVR_BR_CMP) {
                    inv.ops[2].u.cond     = pir_asm_invert_cond(ins->ops[2].u.cond);
                    inv.ops[3].u.block_id = tail.inv_tgt_blk;
                } else {
                    inv.op                = (ins->op == MI_AVR_BR_NZ) ? MI_AVR_BR_Z : MI_AVR_BR_NZ;
                    inv.ops[1].u.block_id = tail.inv_tgt_blk;
                }
                emit_inst(ctx, mf, &inv);
                pic_fsr0_invalidate_all(&ctx->fsr0);
                continue;
            }
#ifdef PIR_VERIFY_ALL
            uint64_t enc_p0 = ctx->obj ? cur_pos(ctx) : 0u;
#endif
            emit_inst(ctx, mf, ins);
#ifdef PIR_VERIFY_ALL
            if (ctx->obj && !ctx->encode_err) {
                uint64_t enc_words = (cur_pos(ctx) - enc_p0) / 2u;
                uint32_t est_words = pic18_est_inst_words(ins);
                if (enc_words > (uint64_t)est_words) {
                    fprintf(stderr, "INTERNAL ERROR: pic18_est_inst_words undercount: op=%u actual=%llu est=%u\n",
                            (unsigned)ins->op, (unsigned long long)enc_words, (unsigned)est_words);
                    abort();
                }
            }
#endif
            pic_fsr0_post_inst(&ctx->fsr0, ins);
        }
    }
    return !ctx->encode_err;
}

static bool pic18_emit_header(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    (void)mod; (void)target;
    Pic18EmitCtx *ctx = (Pic18EmitCtx *)em->ctx;
    if (ctx->out) {
        fputs("; Generated by pirc for Microchip PIC18 (pic18-unknown-elf)\n", ctx->out);
        fputs("\t.text\n\n", ctx->out);
    } else {
        (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    return true;
}

static bool pic18_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Pic18EmitCtx *ctx     = (Pic18EmitCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb           = mf->blocks.len;

    ctx->cur_fn_idx = mf->fn_index;
    uint32_t *redir    = NULL;
    bool     *blk_skip = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &redir, &blk_skip);
    ctx->blk_redir = redir;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic18_est_inst_words(&blk->insts.data[j]);
        }
    }

    if (ctx->out) {
        pir_asm_emit_func_prologue(ctx->out, mod, ctx->target, mf, 0u, "@", pic18_needs_sym_quote);
        ctx->use_short_br = (total_words <= 116u);
        ctx->use_bra      = (total_words <= 960u);
        ctx->local_len    = 0u;
        pic18_emit_blocks_pass(ctx, mf, blk_skip, NULL);
        pir_asm_emit_func_epilogue(ctx->out, mod, ctx->target, mf, pic18_needs_sym_quote);

        if (mf->jtables.len > 0u) {
            fputs("\t.section .rodata\n\t.p2align 1\n", ctx->out);
            for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
                const MJTable *tab = &mf->jtables.data[jt];
                fprintf(ctx->out, "%sJT%u_%u:\n", ctx->lp, mf->fn_index, jt);
                for (uint32_t k = 0u; k < tab->num_entries; ++k) {
                    fprintf(ctx->out, "\t.short %sF%u_B%u\n", ctx->lp, mf->fn_index, redir[tab->targets[k]]);
                }
            }
            fputs("\t.text\n", ctx->out);
        }
        ctx->blk_redir = NULL;
        free(blk_skip);
        free(redir);
        fputc('\n', ctx->out);
        return true;
    }

    /* Direct ELF32 object emission with 3-level branch relaxation. */
    ctx->cur_sec = pir_obj_begin_func_section(ctx->obj, fn, false, 2u);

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

    uint32_t start_rlvl       = (total_words <= 116u) ? 0u : (total_words <= 960u) ? 1u : 2u;
    uint64_t fn_start         = cur_pos(ctx);
    uint32_t fn_sym           = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                   fn_start, 0u,
                                                   pir_obj_bind_from_linkage(fn->linkage),
                                                   PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!actual_blk_off) abort();

    bool ok = false;
    for (uint32_t rlvl = start_rlvl; rlvl < 3u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len      = 0u;
        ctx->local_len    = 0u;
        ctx->encode_err   = false;
        pic_fsr0_invalidate_all(&ctx->fsr0);
        ctx->use_short_br = (rlvl == 0u);
        ctx->use_bra      = (rlvl < 2u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        if (!pic18_emit_blocks_pass(ctx, mf, blk_skip, actual_blk_off)) {
            ok = false;
            break;
        }

        bool bcc_fail    = false;
        bool bra_fail    = false;
        bool need_anchor = (mf->jtables.len > 0u);
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const Pic18Fixup *fx = &ctx->fixups[fi];
            if (fx->kind == PIC18_FIX_BCC8_LOC) {
                if (!patch_bcc(ctx, fx->pos, fx->bcc_base, ctx->local_off[fx->target])) {
                    ctx->encode_err = true;
                }
            } else if (fx->kind == PIC18_FIX_BRA11_LOC) {
                if (!patch_bra(ctx, fx->pos, ctx->local_off[fx->target])) {
                    ctx->encode_err = true;
                }
            } else if (fx->kind == PIC18_FIX_BCC8_BLK) {
                if (!patch_bcc(ctx, fx->pos, fx->bcc_base, actual_blk_off[fx->target])) bcc_fail = true;
            } else if (fx->kind == PIC18_FIX_BRA11_BLK) {
                if (!patch_bra(ctx, fx->pos, actual_blk_off[fx->target])) bra_fail = true;
            } else if (fx->kind == PIC18_FIX_GOTO20_BLK) {
                need_anchor = true;
            }
        }
        if (ctx->encode_err) { ok = false; break; }
        if (bra_fail) {
            if (rlvl < 1u) rlvl = 1u;
            continue;
        }
        if (bcc_fail) continue;

        if (need_anchor) {
            char aname[64];
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t fn_base_sym = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                      fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const Pic18Fixup *fx = &ctx->fixups[fi];
                if (fx->kind != PIC18_FIX_GOTO20_BLK) continue;
                int64_t add = (int64_t)(actual_blk_off[fx->target] - fn_start);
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
    free(blk_skip);
    free(redir);
    return ok;
}

static bool pic18_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    Pic18EmitCtx *ctx = (Pic18EmitCtx *)em->ctx;
    if (ctx->out) {
        pir_asm_emit_globals(ctx->out, mod, target, pic18_needs_sym_quote);
        return true;
    }
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool pic18_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    (void)mod; (void)target;
    Pic18EmitCtx *ctx = (Pic18EmitCtx *)em->ctx;
    free(ctx->local_off);
    free(ctx->fixups);
    ctx->local_off = NULL;
    ctx->local_len = ctx->local_cap = 0u;
    ctx->fixups    = NULL;
    ctx->fix_len   = ctx->fix_cap = 0u;
    return true;
}

static void pic18_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                      const PirTargetSpec *target) {
    Pic18EmitCtx *ctx = (Pic18EmitCtx *)calloc(1u, sizeof(Pic18EmitCtx));
    if (!ctx) abort();
    ctx->out               = out;
    ctx->obj               = obj;
    ctx->target            = target;
    ctx->lp                = pir_asm_lbl_pfx(target);
    em->ctx                = ctx;
    em->emit_module_header = pic18_emit_header;
    em->emit_function      = pic18_emit_function;
    em->emit_globals       = pic18_emit_globals;
    em->emit_module_footer = pic18_emit_footer;
}

void pir_pic18_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    pic18_emitter_init_common(em, out, NULL, target);
}

void pir_pic18_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    pic18_emitter_init_common(em, NULL, obj, target);
}

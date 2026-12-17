/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * WDC 65816 Native 16-bit Mode Unified Assembly + Direct ELF32 Binary Emitter.
 *
 * Runs in full 65816 native mode (CLC; XCE; REP #$30 -> M=0 16-bit A, X=0 16-bit X/Y,
 * Direct Page D=$0000, Bank 0 flat 64 KiB address space).
 *
 * Invariant: every MIR instruction enters and leaves with M=0, X=0.
 * Width-1 (i8) memory loads/stores, right shifts, and compares bracket strictly
 * with SEP #$20 ... REP #$20 (REP #$20 clears ONLY bit 5 M, preserving N/V/Z/C!).
 *
 * A single lowering engine drives BOTH text assembly (-S) and direct ELF32
 * binary object emission (-c, EM_MOS=6502, e_flags=0x0010, SHT_RELA).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/mos65/mos65_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OP_BPL 0x10u
#define OP_BMI 0x30u
#define OP_BVC 0x50u
#define OP_BVS 0x70u
#define OP_BRA 0x80u
#define OP_BRL 0x82u
#define OP_BCC 0x90u
#define OP_BCS 0xB0u
#define OP_BNE 0xD0u
#define OP_BEQ 0xF0u

#define ALU_ORA 0x00u
#define ALU_AND 0x20u
#define ALU_EOR 0x40u
#define ALU_ADC 0x60u
#define ALU_CMP 0xC0u
#define ALU_SBC 0xE0u

typedef enum {
    M16_FIX_REL8_LOCAL = 0,
    M16_FIX_REL8_BLK,
    M16_FIX_REL16_BLK,
    M16_FIX_ABS16_BLK,
    M16_FIX_ABS16_OFF
} M16FixKind;

typedef struct {
    M16FixKind kind;
    uint64_t   pos;
    uint32_t   target;
    int64_t    addend;
} M16Fixup;

typedef struct {
    FILE                *out;
    PirObj              *obj;
    const PirTargetSpec *target;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    uint64_t        fn_start;
    const uint32_t *blk_redir;
    const uint32_t *blk_est_off;
    uint32_t        cur_blk;
    bool            force_long_br;
    bool            encode_err;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    M16Fixup       *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    /* Intra-block 16-bit Y index register cache */
    bool            y_valid;
    uint16_t        y_val;
} M65816Ctx;

static void y_reset(M65816Ctx *c) {
    c->y_valid = false;
}

static uint32_t redir_blk(const M65816Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const M65816Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static void emit_b(M65816Ctx *c, uint8_t b) {
    if (c->obj) pir_obj_emit_u8(c->obj, c->cur_sec, b);
}

static void emit_u16_le(M65816Ctx *c, uint16_t v) {
    if (c->obj) {
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(v & 0xFFu));
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)((v >> 8u) & 0xFFu));
    }
}

static uint32_t new_local(M65816Ctx *c) {
    uint32_t id = c->local_seq++;
    if (c->obj) {
        if (id >= c->local_cap) {
            uint32_t nc = c->local_cap ? c->local_cap * 2u : 64u;
            while (nc <= id) nc *= 2u;
            uint64_t *nl = (uint64_t *)realloc(c->local_off, (size_t)nc * sizeof(uint64_t));
            if (!nl) abort();
            for (uint32_t i = c->local_cap; i < nc; ++i) nl[i] = UINT64_MAX;
            c->local_off = nl;
            c->local_cap = nc;
        }
        c->local_off[id] = UINT64_MAX;
    }
    return id;
}

static void add_fixup(M65816Ctx *c, M16FixKind kind, uint64_t pos, uint32_t target, int64_t addend) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        M16Fixup *nf = (M16Fixup *)realloc(c->fixups, (size_t)nc * sizeof(M16Fixup));
        if (!nf) abort();
        c->fixups  = nf;
        c->fix_cap = nc;
    }
    c->fixups[c->fix_len].kind   = kind;
    c->fixups[c->fix_len].pos    = pos;
    c->fixups[c->fix_len].target = target;
    c->fixups[c->fix_len].addend = addend;
    c->fix_len++;
}

static void emit_local_lbl(M65816Ctx *c, uint32_t id) {
    y_reset(c);
    if (c->out) fprintf(c->out, ".Lm%u:\n", id);
    else c->local_off[id] = cur_pos(c);
}

static const char *br_mnem(uint8_t op) {
    switch (op) {
        case OP_BPL: return "BPL";
        case OP_BMI: return "BMI";
        case OP_BVC: return "BVC";
        case OP_BVS: return "BVS";
        case OP_BRA: return "BRA";
        case OP_BCC: return "BCC";
        case OP_BCS: return "BCS";
        case OP_BNE: return "BNE";
        case OP_BEQ: return "BEQ";
        default:     return "BNE";
    }
}

static uint8_t invert_br_op(uint8_t op) {
    return (uint8_t)(op ^ 0x20u);
}

static bool blk_short_safe(const M65816Ctx *c, uint32_t tb) {
    if (c->force_long_br || !c->blk_est_off) return false;
    int64_t from = (int64_t)c->blk_est_off[c->cur_blk + 1u];
    int64_t to   = (int64_t)c->blk_est_off[tb];
    int64_t d    = to - from;
    return d >= -100 && d <= 100;
}

/* =========================================================================
 * Low-level Dual ASM / ELF32 Primitives (16-bit M=0, X=0 default)
 * ========================================================================= */

static void op_imp(M65816Ctx *c, const char *mn, uint8_t opc) {
    if (c->out) fprintf(c->out, "\t%s\n", mn);
    else emit_b(c, opc);
}

static void op_imm8(M65816Ctx *c, const char *mn, uint8_t opc, uint8_t v) {
    if (c->out) fprintf(c->out, "\t%s #$%02X\n", mn, (unsigned)v);
    else { emit_b(c, opc); emit_b(c, v); }
}

static void op_imm16(M65816Ctx *c, const char *mn, uint8_t opc, uint16_t v) {
    if (c->out) fprintf(c->out, "\t%s #$%04X\n", mn, (unsigned)v);
    else { emit_b(c, opc); emit_u16_le(c, v); }
}

static void op_dp(M65816Ctx *c, const char *mn, uint8_t opc, uint8_t dp) {
    if (c->out) fprintf(c->out, "\t%s $%02X\n", mn, (unsigned)dp);
    else { emit_b(c, opc); emit_b(c, dp); }
}

static void op_inddp(M65816Ctx *c, const char *mn, uint8_t opc, uint8_t dp) {
    if (c->out) fprintf(c->out, "\t%s ($%02X)\n", mn, (unsigned)dp);
    else { emit_b(c, opc); emit_b(c, dp); }
}

static void op_inddp_y(M65816Ctx *c, const char *mn, uint8_t opc, uint8_t dp) {
    if (c->out) fprintf(c->out, "\t%s ($%02X),Y\n", mn, (unsigned)dp);
    else { emit_b(c, opc); emit_b(c, dp); }
}

static void emit_clc(M65816Ctx *c)   { op_imp(c, "CLC", 0x18u); }
static void emit_sec(M65816Ctx *c)   { op_imp(c, "SEC", 0x38u); }
static void emit_sei(M65816Ctx *c)   { op_imp(c, "SEI", 0x78u); }
static void emit_php(M65816Ctx *c)   { op_imp(c, "PHP", 0x08u); }
static void emit_plp(M65816Ctx *c)   { op_imp(c, "PLP", 0x28u); }
static void emit_tax(M65816Ctx *c)   { op_imp(c, "TAX", 0xAAu); }
static void emit_dex(M65816Ctx *c)   { op_imp(c, "DEX", 0xCAu); }
static void emit_iny(M65816Ctx *c)   { op_imp(c, "INY", 0xC8u); if (c->y_valid) c->y_val = (uint16_t)(c->y_val + 1u); }
static void emit_dey(M65816Ctx *c)   { op_imp(c, "DEY", 0x88u); if (c->y_valid) c->y_val = (uint16_t)(c->y_val - 1u); }
static void emit_asl_a(M65816Ctx *c) { op_imp(c, "ASL A", 0x0Au); }
static void emit_lsr_a(M65816Ctx *c) { op_imp(c, "LSR A", 0x4Au); }
static void emit_ror_a(M65816Ctx *c) { op_imp(c, "ROR A", 0x6Au); }
static void emit_xba(M65816Ctx *c)   { op_imp(c, "XBA", 0xEBu); }
static void emit_rts(M65816Ctx *c)   { op_imp(c, "RTS", 0x60u); }
static void emit_brk(M65816Ctx *c)   { op_imp(c, "BRK", 0x00u); }
static void emit_sep20(M65816Ctx *c) { op_imm8(c, "SEP", 0xE2u, 0x20u); }
static void emit_rep20(M65816Ctx *c) { op_imm8(c, "REP", 0xC2u, 0x20u); }

static void emit_lda_imm16(M65816Ctx *c, uint16_t v) { op_imm16(c, "LDA", 0xA9u, v); }
static void emit_ldx_imm16(M65816Ctx *c, uint16_t v) { op_imm16(c, "LDX", 0xA2u, v); }
static void emit_cpx_imm16(M65816Ctx *c, uint16_t v) { op_imm16(c, "CPX", 0xE0u, v); }

static void emit_ldy_imm16(M65816Ctx *c, uint16_t v) {
    if (c->y_valid) {
        if (c->y_val == v) return;
        if ((uint16_t)(c->y_val + 1u) == v) { emit_iny(c); return; }
        if ((uint16_t)(c->y_val - 1u) == v) { emit_dey(c); return; }
    }
    op_imm16(c, "LDY", 0xA0u, v);
    c->y_valid = true;
    c->y_val   = v;
}

static void emit_lda_dp(M65816Ctx *c, uint8_t dp) { op_dp(c, "LDA", 0xA5u, dp); }
static void emit_sta_dp(M65816Ctx *c, uint8_t dp) { op_dp(c, "STA", 0x85u, dp); }
static void emit_stz_dp(M65816Ctx *c, uint8_t dp) { op_dp(c, "STZ", 0x64u, dp); }
static void emit_inc_dp(M65816Ctx *c, uint8_t dp) { op_dp(c, "INC", 0xE6u, dp); }
static void emit_dec_dp(M65816Ctx *c, uint8_t dp) { op_dp(c, "DEC", 0xC6u, dp); }

static const char *alu_mnem(uint8_t base) {
    switch (base) {
        case ALU_ORA: return "ORA";
        case ALU_AND: return "AND";
        case ALU_EOR: return "EOR";
        case ALU_ADC: return "ADC";
        case ALU_CMP: return "CMP";
        case ALU_SBC: return "SBC";
        default:      return "ORA";
    }
}

static void emit_alu_dp(M65816Ctx *c, uint8_t base, uint8_t dp) {
    op_dp(c, alu_mnem(base), (uint8_t)(base + 0x05u), dp);
}

static void emit_alu_imm16(M65816Ctx *c, uint8_t base, uint16_t imm) {
    op_imm16(c, alu_mnem(base), (uint8_t)(base + 0x09u), imm);
}

static void emit_alu_imm8(M65816Ctx *c, uint8_t base, uint8_t imm) {
    op_imm8(c, alu_mnem(base), (uint8_t)(base + 0x09u), imm);
}

static void emit_lda_inddp(M65816Ctx *c, uint8_t dp)   { op_inddp(c, "LDA", 0xB2u, dp); }
static void emit_sta_inddp(M65816Ctx *c, uint8_t dp)   { op_inddp(c, "STA", 0x92u, dp); }
static void emit_lda_inddp_y(M65816Ctx *c, uint8_t dp) { op_inddp_y(c, "LDA", 0xB1u, dp); }
static void emit_sta_inddp_y(M65816Ctx *c, uint8_t dp) { op_inddp_y(c, "STA", 0x91u, dp); }

static void emit_br_local(M65816Ctx *c, uint8_t op, uint32_t lbl) {
    if (c->out) {
        fprintf(c->out, "\t%s .Lm%u\n", br_mnem(op), lbl);
    } else {
        emit_b(c, op);
        uint64_t p = cur_pos(c);
        emit_b(c, 0u);
        add_fixup(c, M16_FIX_REL8_LOCAL, p, lbl, 0);
    }
}

static void emit_jmp_blk(M65816Ctx *c, uint32_t tb) {
    if (blk_short_safe(c, tb)) {
        if (c->out) {
            fprintf(c->out, "\tBRA .LF%u_B%u\n", c->cur_fn_idx, tb);
        } else {
            emit_b(c, OP_BRA);
            uint64_t p = cur_pos(c);
            emit_b(c, 0u);
            add_fixup(c, M16_FIX_REL8_BLK, p, tb, 0);
        }
    } else {
        if (c->out) {
            fprintf(c->out, "\tBRL .LF%u_B%u\n", c->cur_fn_idx, tb);
        } else {
            emit_b(c, OP_BRL);
            uint64_t p = cur_pos(c);
            emit_u16_le(c, 0u);
            add_fixup(c, M16_FIX_REL16_BLK, p, tb, 0);
        }
    }
}

static void emit_cond_blk(M65816Ctx *c, uint8_t op, uint32_t tb) {
    if (blk_short_safe(c, tb)) {
        if (c->out) {
            fprintf(c->out, "\t%s .LF%u_B%u\n", br_mnem(op), c->cur_fn_idx, tb);
        } else {
            emit_b(c, op);
            uint64_t p = cur_pos(c);
            emit_b(c, 0u);
            add_fixup(c, M16_FIX_REL8_BLK, p, tb, 0);
        }
    } else {
        uint32_t skip = new_local(c);
        emit_br_local(c, invert_br_op(op), skip);
        if (c->out) {
            fprintf(c->out, "\tBRL .LF%u_B%u\n", c->cur_fn_idx, tb);
        } else {
            emit_b(c, OP_BRL);
            uint64_t p = cur_pos(c);
            emit_u16_le(c, 0u);
            add_fixup(c, M16_FIX_REL16_BLK, p, tb, 0);
        }
        emit_local_lbl(c, skip);
    }
}

static void emit_jsr_sym(M65816Ctx *c, const char *name) {
    y_reset(c);
    if (c->out) {
        fputs("\tJSR ", c->out);
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        fputc('\n', c->out);
    } else {
        emit_b(c, 0x20u);
        uint64_t p = cur_pos(c);
        emit_u16_le(c, 0u);
        uint32_t si = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, p, si, R_MOS_ADDR16, 0);
    }
}

static void emit_lda_sym16(M65816Ctx *c, const char *name, int64_t off) {
    if (c->out) {
        fputs("\tLDA #", c->out);
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        if (off > 0) fprintf(c->out, "+%lld", (long long)off);
        else if (off < 0) fprintf(c->out, "%lld", (long long)off);
        fputc('\n', c->out);
    } else {
        emit_b(c, 0xA9u);
        uint64_t p = cur_pos(c);
        emit_u16_le(c, 0u);
        uint32_t si = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, p, si, R_MOS_ADDR16, off);
    }
}

static void emit_add_dp_imm16(M65816Ctx *c, uint8_t d, uint8_t a, uint16_t imm) {
    if (imm == 0u) {
        if (d != a) { emit_lda_dp(c, a); emit_sta_dp(c, d); }
        return;
    }
    if (d == a && imm == 1u) { emit_inc_dp(c, d); return; }
    if (d == a && imm == 2u) { emit_inc_dp(c, d); emit_inc_dp(c, d); return; }
    if (d == a && imm == 0xFFFFu) { emit_dec_dp(c, d); return; }
    if (d == a && imm == 0xFFFEu) { emit_dec_dp(c, d); emit_dec_dp(c, d); return; }
    emit_clc(c);
    emit_lda_dp(c, a);
    emit_alu_imm16(c, ALU_ADC, imm);
    emit_sta_dp(c, d);
}

static void emit_load_mem(M65816Ctx *c, uint8_t d, MPReg base, int16_t disp, uint8_t w) {
    uint8_t bdp = mos65_zp_lo(base);
    uint8_t ptr_dp = bdp;
    uint16_t yoff  = 0u;
    if (disp < 0) {
        /* Negative offset: compute wrapped 16-bit address in Bank 0 ZP_PTR. */
        emit_add_dp_imm16(c, MOS65_ZP_PTR, bdp, (uint16_t)disp);
        ptr_dp = MOS65_ZP_PTR;
        yoff   = 0u;
    } else {
        yoff = (uint16_t)disp;
    }
    if (w == 1u) {
        if (yoff > 0u) emit_ldy_imm16(c, yoff);
        emit_sep20(c);
        if (yoff == 0u) emit_lda_inddp(c, ptr_dp);
        else            emit_lda_inddp_y(c, ptr_dp);
        emit_sta_dp(c, d);
        emit_rep20(c);
        return;
    }
    if (yoff == 0u) {
        emit_lda_inddp(c, ptr_dp);
    } else {
        emit_ldy_imm16(c, yoff);
        emit_lda_inddp_y(c, ptr_dp);
    }
    emit_sta_dp(c, d);
}

static void emit_store_mem(M65816Ctx *c, uint8_t s, MPReg base, int16_t disp, uint8_t w) {
    uint8_t bdp = mos65_zp_lo(base);
    uint8_t ptr_dp = bdp;
    uint16_t yoff  = 0u;
    if (disp < 0) {
        emit_add_dp_imm16(c, MOS65_ZP_PTR, bdp, (uint16_t)disp);
        ptr_dp = MOS65_ZP_PTR;
        yoff   = 0u;
    } else {
        yoff = (uint16_t)disp;
    }
    if (w == 1u) {
        if (yoff > 0u) emit_ldy_imm16(c, yoff);
        emit_sep20(c);
        emit_lda_dp(c, s);
        if (yoff == 0u) emit_sta_inddp(c, ptr_dp);
        else            emit_sta_inddp_y(c, ptr_dp);
        emit_rep20(c);
        return;
    }
    if (yoff > 0u) emit_ldy_imm16(c, yoff);
    emit_lda_dp(c, s);
    if (yoff == 0u) emit_sta_inddp(c, ptr_dp);
    else            emit_sta_inddp_y(c, ptr_dp);
}

static void emit_cmp_branch_core(M65816Ctx *c, uint8_t w, uint8_t adp,
                                 bool rhs_is_imm, uint8_t bdp, uint16_t raw_imm,
                                 MCond cc, bool tgt_is_blk, uint32_t tgt) {
    if (rhs_is_imm) {
        MCond ncc = cc;
        uint16_t imm = 0u;
        Mos65CmpKind kind = mos65_norm_cmp_imm(cc, w, raw_imm, &ncc, &imm);
        if (kind == MOS65_CMP_ALWAYS_TRUE) {
            if (tgt_is_blk) emit_jmp_blk(c, tgt);
            else            emit_br_local(c, OP_BRA, tgt);
            return;
        }
        if (kind == MOS65_CMP_ALWAYS_FALSE) return;
        cc = ncc;
        raw_imm = imm;
    } else {
        if (cc == MCOND_GT) { uint8_t t = adp; adp = bdp; bdp = t; cc = MCOND_LT; }
        else if (cc == MCOND_LE) { uint8_t t = adp; adp = bdp; bdp = t; cc = MCOND_GE; }
        else if (cc == MCOND_HI) { uint8_t t = adp; adp = bdp; bdp = t; cc = MCOND_CC; }
        else if (cc == MCOND_LS) { uint8_t t = adp; adp = bdp; bdp = t; cc = MCOND_CS; }
    }

    if (w == 1u) {
        /* 8-bit compare inside SEP #$20 ... REP #$20; REP #$20 preserves N, V, Z, C! */
        uint8_t imm8 = (uint8_t)(raw_imm & 0xFFu);
        if (rhs_is_imm && imm8 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
            emit_sep20(c);
            emit_lda_dp(c, adp);
            emit_rep20(c);
            uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : (cc == MCOND_NE) ? OP_BNE
                        : (cc == MCOND_LT) ? OP_BMI : OP_BPL;
            if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
            else            emit_br_local(c, bop, tgt);
            return;
        }
        if (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_CC || cc == MCOND_CS) {
            emit_sep20(c);
            emit_lda_dp(c, adp);
            if (rhs_is_imm) emit_alu_imm8(c, ALU_CMP, imm8);
            else            emit_alu_dp(c, ALU_CMP, bdp);
            emit_rep20(c);
            uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : (cc == MCOND_NE) ? OP_BNE
                        : (cc == MCOND_CC) ? OP_BCC : OP_BCS;
            if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
            else            emit_br_local(c, bop, tgt);
            return;
        }
        /* Signed 8-bit LT / GE */
        uint32_t no_ovf = new_local(c);
        emit_sep20(c);
        emit_sec(c);
        emit_lda_dp(c, adp);
        if (rhs_is_imm) emit_alu_imm8(c, ALU_SBC, imm8);
        else            emit_alu_dp(c, ALU_SBC, bdp);
        emit_br_local(c, OP_BVC, no_ovf);
        emit_alu_imm8(c, ALU_EOR, 0x80u);
        emit_local_lbl(c, no_ovf);
        emit_rep20(c);
        uint8_t bop = (cc == MCOND_LT) ? OP_BMI : OP_BPL;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }

    /* Native 16-bit compare (M=0)! */
    if (rhs_is_imm && raw_imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
        emit_lda_dp(c, adp);
        uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : (cc == MCOND_NE) ? OP_BNE
                    : (cc == MCOND_LT) ? OP_BMI : OP_BPL;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }
    if (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_CC || cc == MCOND_CS) {
        emit_lda_dp(c, adp);
        if (rhs_is_imm) emit_alu_imm16(c, ALU_CMP, raw_imm);
        else            emit_alu_dp(c, ALU_CMP, bdp);
        uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : (cc == MCOND_NE) ? OP_BNE
                    : (cc == MCOND_CC) ? OP_BCC : OP_BCS;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }
    /* Signed 16-bit LT / GE */
    uint32_t no_ovf = new_local(c);
    emit_sec(c);
    emit_lda_dp(c, adp);
    if (rhs_is_imm) emit_alu_imm16(c, ALU_SBC, raw_imm);
    else            emit_alu_dp(c, ALU_SBC, bdp);
    emit_br_local(c, OP_BVC, no_ovf);
    emit_alu_imm16(c, ALU_EOR, 0x8000u);
    emit_local_lbl(c, no_ovf);
    uint8_t bop = (cc == MCOND_LT) ? OP_BMI : OP_BPL;
    if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
    else            emit_br_local(c, bop, tgt);
}

static void emit_copy_dp(M65816Ctx *c, uint8_t d, uint8_t s) {
    if (d == s) return;
    emit_lda_dp(c, s);
    emit_sta_dp(c, d);
}

/* =========================================================================
 * MIR Instruction Lowering (65816 Native 16-bit Mode)
 * ========================================================================= */

static void emit_mir_inst(M65816Ctx *c, const MFunc *mf, const MInst *ins,
                          bool invert_br, uint32_t inv_tgt_blk) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint16_t v = (uint16_t)ins->ops[1].u.imm;
            if (ins->width == 1u) v &= 0xFFu;
            if (v == 0u) emit_stz_dp(c, d);
            else { emit_lda_imm16(c, v); emit_sta_dp(c, d); }
            return;
        }

        case MI_AVR_MOV:
        case MI_COPY:
            emit_copy_dp(c, mos65_zp_lo(ins->ops[0].u.preg), mos65_zp_lo(ins->ops[1].u.preg));
            return;

        case MI_AVR_SYM_ADDR: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            emit_lda_sym16(c, ins->ops[1].u.sym.name, ins->ops[1].u.sym.offset);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t s = mos65_zp_lo(ins->ops[1].u.preg);
            emit_lda_dp(c, s);
            emit_alu_imm16(c, ALU_AND, 0x00FFu);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_SEXT8: {
            /* Branchless 8->16 sign extend: ((s & 0xFF) ^ 0x80) - 0x80 */
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t s = mos65_zp_lo(ins->ops[1].u.preg);
            emit_lda_dp(c, s);
            emit_alu_imm16(c, ALU_AND, 0x00FFu);
            emit_alu_imm16(c, ALU_EOR, 0x0080u);
            emit_sec(c);
            emit_alu_imm16(c, ALU_SBC, 0x0080u);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_IN_SP:
            emit_copy_dp(c, mos65_zp_lo(ins->ops[0].u.preg), mos65_zp_lo(MOS65_SP));
            return;

        case MI_AVR_OUT_SP:
            emit_copy_dp(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(ins->ops[0].u.preg));
            return;

        case MI_AVR_ADJ_SP:
            emit_add_dp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP),
                              (uint16_t)(int16_t)ins->ops[0].u.imm);
            return;

        case MI_AVR_PUSH:
            emit_add_dp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP), 0xFFFEu);
            emit_store_mem(c, mos65_zp_lo(ins->ops[0].u.preg), MOS65_SP, 0, 2u);
            return;

        case MI_AVR_POP:
            emit_load_mem(c, mos65_zp_lo(ins->ops[0].u.preg), MOS65_SP, 0, 2u);
            emit_add_dp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP), 2u);
            return;

        case MI_AVR_LD:
            emit_load_mem(c, mos65_zp_lo(ins->ops[0].u.preg),
                          ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, ins->width);
            return;

        case MI_AVR_ST:
            emit_store_mem(c, mos65_zp_lo(ins->ops[0].u.preg),
                           ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, ins->width);
            return;

        case MI_AVR_ADD: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t b = mos65_zp_lo(ins->ops[2].u.preg);
            emit_clc(c);
            emit_lda_dp(c, a);
            emit_alu_dp(c, ALU_ADC, b);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_SUB: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t b = mos65_zp_lo(ins->ops[2].u.preg);
            emit_sec(c);
            emit_lda_dp(c, a);
            emit_alu_dp(c, ALU_SBC, b);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_ADDI: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a = mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t imm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) imm &= 0xFFu;
            emit_add_dp_imm16(c, d, a, imm);
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            uint8_t base = (ins->op == MI_AVR_AND) ? ALU_AND
                         : (ins->op == MI_AVR_OR)  ? ALU_ORA : ALU_EOR;
            emit_lda_dp(c, mos65_zp_lo(ins->ops[1].u.preg));
            emit_alu_dp(c, base, mos65_zp_lo(ins->ops[2].u.preg));
            emit_sta_dp(c, mos65_zp_lo(ins->ops[0].u.preg));
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a = mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) imm &= 0xFFu;
            if (ins->op == MI_AVR_ANDI && imm == 0u) {
                emit_stz_dp(c, d);
                return;
            }
            uint8_t base = (ins->op == MI_AVR_ANDI) ? ALU_AND
                         : (ins->op == MI_AVR_ORI)  ? ALU_ORA : ALU_EOR;
            emit_lda_dp(c, a);
            emit_alu_imm16(c, base, imm);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint8_t w  = ins->width;
            uint8_t d  = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a  = mos65_zp_lo(ins->ops[1].u.preg);
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (s == 0u) { emit_copy_dp(c, d, a); return; }
            if (w == 1u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_lda_dp(c, a);
                    for (uint32_t i = 0u; i < s; ++i) emit_asl_a(c);
                    emit_sta_dp(c, d);
                } else {
                    emit_sep20(c);
                    emit_lda_dp(c, a);
                    if (ins->op == MI_AVR_SHRI) {
                        for (uint32_t i = 0u; i < s; ++i) emit_lsr_a(c);
                    } else {
                        for (uint32_t i = 0u; i < s; ++i) {
                            emit_alu_imm8(c, ALU_CMP, 0x80u);
                            emit_ror_a(c);
                        }
                    }
                    emit_sta_dp(c, d);
                    emit_rep20(c);
                }
                return;
            }
            /* Native 16-bit shifts with XBA fast paths! */
            if (s == 8u) {
                emit_lda_dp(c, a);
                emit_xba(c);
                if (ins->op == MI_AVR_SHLI) {
                    emit_alu_imm16(c, ALU_AND, 0xFF00u);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_alu_imm16(c, ALU_AND, 0x00FFu);
                } else {
                    emit_alu_imm16(c, ALU_AND, 0x00FFu);
                    emit_alu_imm16(c, ALU_EOR, 0x0080u);
                    emit_sec(c);
                    emit_alu_imm16(c, ALU_SBC, 0x0080u);
                }
                emit_sta_dp(c, d);
                return;
            }
            if (s <= 4u) {
                emit_lda_dp(c, a);
                for (uint32_t i = 0u; i < s; ++i) {
                    if (ins->op == MI_AVR_SHLI) emit_asl_a(c);
                    else if (ins->op == MI_AVR_SHRI) emit_lsr_a(c);
                    else { emit_alu_imm16(c, ALU_CMP, 0x8000u); emit_ror_a(c); }
                }
                emit_sta_dp(c, d);
                return;
            }
            if (s > 8u) {
                uint32_t rem = s - 8u;
                emit_lda_dp(c, a);
                emit_xba(c);
                if (ins->op == MI_AVR_SHLI) {
                    emit_alu_imm16(c, ALU_AND, 0xFF00u);
                    for (uint32_t i = 0u; i < rem; ++i) emit_asl_a(c);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_alu_imm16(c, ALU_AND, 0x00FFu);
                    for (uint32_t i = 0u; i < rem; ++i) emit_lsr_a(c);
                } else {
                    emit_alu_imm16(c, ALU_AND, 0x00FFu);
                    emit_alu_imm16(c, ALU_EOR, 0x0080u);
                    emit_sec(c);
                    emit_alu_imm16(c, ALU_SBC, 0x0080u);
                    for (uint32_t i = 0u; i < rem; ++i) {
                        emit_alu_imm16(c, ALU_CMP, 0x8000u);
                        emit_ror_a(c);
                    }
                }
                emit_sta_dp(c, d);
                return;
            }
            /* 5 <= s <= 7 */
            uint32_t lp = new_local(c);
            emit_ldx_imm16(c, (uint16_t)s);
            emit_lda_dp(c, a);
            emit_local_lbl(c, lp);
            if (ins->op == MI_AVR_SHLI) emit_asl_a(c);
            else if (ins->op == MI_AVR_SHRI) emit_lsr_a(c);
            else { emit_alu_imm16(c, ALU_CMP, 0x8000u); emit_ror_a(c); }
            emit_dex(c);
            emit_br_local(c, OP_BNE, lp);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            uint8_t w = ins->width;
            uint8_t d = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t b = mos65_zp_lo(ins->ops[2].u.preg);
            uint16_t mask = (w == 1u) ? 7u : 15u;
            uint32_t lp = new_local(c);
            uint32_t dn = new_local(c);
            emit_lda_dp(c, b);
            emit_alu_imm16(c, ALU_AND, mask);
            emit_tax(c);
            if (w == 1u && ins->op != MI_AVR_SHL) {
                emit_sep20(c);
                emit_lda_dp(c, a);
                emit_cpx_imm16(c, 0u);
                emit_br_local(c, OP_BEQ, dn);
                emit_local_lbl(c, lp);
                if (ins->op == MI_AVR_SHR) {
                    emit_lsr_a(c);
                } else {
                    emit_alu_imm8(c, ALU_CMP, 0x80u);
                    emit_ror_a(c);
                }
                emit_dex(c);
                emit_br_local(c, OP_BNE, lp);
                emit_local_lbl(c, dn);
                emit_sta_dp(c, d);
                emit_rep20(c);
                return;
            }
            emit_lda_dp(c, a);
            emit_cpx_imm16(c, 0u);
            emit_br_local(c, OP_BEQ, dn);
            emit_local_lbl(c, lp);
            if (ins->op == MI_AVR_SHL) emit_asl_a(c);
            else if (ins->op == MI_AVR_SHR) emit_lsr_a(c);
            else { emit_alu_imm16(c, ALU_CMP, 0x8000u); emit_ror_a(c); }
            emit_dex(c);
            emit_br_local(c, OP_BNE, lp);
            emit_local_lbl(c, dn);
            emit_sta_dp(c, d);
            return;
        }

        case MI_AVR_CMP_SET: {
            uint8_t d   = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t a   = mos65_zp_lo(ins->ops[1].u.preg);
            bool is_imm = (ins->ops[2].kind == MOP_IMM);
            uint8_t b   = is_imm ? 0u : mos65_zp_lo(ins->ops[2].u.preg);
            uint16_t iv = is_imm ? (uint16_t)ins->ops[2].u.imm : 0u;
            MCond cc    = ins->ops[3].u.cond;

            if (is_imm) {
                MCond ncc = cc;
                uint16_t nimm = 0u;
                Mos65CmpKind kind = mos65_norm_cmp_imm(cc, ins->width, iv, &ncc, &nimm);
                if (kind == MOS65_CMP_ALWAYS_TRUE) {
                    emit_lda_imm16(c, 1u);
                    emit_sta_dp(c, d);
                    return;
                }
                if (kind == MOS65_CMP_ALWAYS_FALSE) {
                    emit_stz_dp(c, d);
                    return;
                }
                cc = ncc;
                iv = nimm;
            }
            uint32_t t_lbl = new_local(c);
            uint32_t d_lbl = new_local(c);
            emit_cmp_branch_core(c, ins->width, a, is_imm, b, iv, cc, false, t_lbl);
            emit_stz_dp(c, d);
            emit_br_local(c, OP_BRA, d_lbl);
            emit_local_lbl(c, t_lbl);
            emit_lda_imm16(c, 1u);
            emit_sta_dp(c, d);
            emit_local_lbl(c, d_lbl);
            return;
        }

        case MI_AVR_SELECT: {
            uint8_t d  = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t cl = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t t  = mos65_zp_lo(ins->ops[2].u.preg);
            uint8_t f  = mos65_zp_lo(ins->ops[3].u.preg);
            uint32_t fl = new_local(c);
            uint32_t dn = new_local(c);
            emit_sep20(c);
            emit_lda_dp(c, cl);
            emit_rep20(c);
            emit_br_local(c, OP_BEQ, fl);
            emit_copy_dp(c, d, t);
            emit_br_local(c, OP_BRA, dn);
            emit_local_lbl(c, fl);
            emit_copy_dp(c, d, f);
            emit_local_lbl(c, dn);
            return;
        }

        case MI_AVR_JMP:
            emit_jmp_blk(c, redir_blk(c, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            uint8_t r = mos65_zp_lo(ins->ops[0].u.preg);
            uint32_t tb = invert_br ? inv_tgt_blk : redir_blk(c, ins->ops[1].u.block_id);
            bool want_nz = (ins->op == MI_AVR_BR_NZ) ^ invert_br;
            if (ins->width == 1u) {
                emit_sep20(c);
                emit_lda_dp(c, r);
                emit_rep20(c);
            } else {
                emit_lda_dp(c, r);
            }
            emit_cond_blk(c, want_nz ? OP_BNE : OP_BEQ, tb);
            return;
        }

        case MI_AVR_BR_CMP: {
            uint8_t a   = mos65_zp_lo(ins->ops[0].u.preg);
            bool is_imm = (ins->ops[1].kind == MOP_IMM);
            uint8_t b   = is_imm ? 0u : mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t iv = is_imm ? (uint16_t)ins->ops[1].u.imm : 0u;
            MCond cc    = ins->ops[2].u.cond;
            uint32_t tb = invert_br ? inv_tgt_blk : redir_blk(c, ins->ops[3].u.block_id);
            if (invert_br) cc = mos65_invert_cond(cc);
            emit_cmp_branch_core(c, ins->width, a, is_imm, b, iv, cc, true, tb);
            return;
        }

        case MI_AVR_CALL:
            emit_jsr_sym(c, ins->ops[0].u.sym.name);
            return;

        case MI_AVR_ICALL: {
            uint8_t fn_dp = mos65_zp_lo(ins->ops[0].u.preg);
            emit_copy_dp(c, MOS65_ZP_PTR, fn_dp);
            emit_ldx_imm16(c, 0u);
            y_reset(c);
            if (c->out) {
                fprintf(c->out, "\tJSR ($%04X,X)\n", (unsigned)MOS65_ZP_PTR);
            } else {
                emit_b(c, 0xFCu);
                emit_u16_le(c, (uint16_t)MOS65_ZP_PTR);
            }
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            uint8_t idp = mos65_zp_lo(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(c, jt->default_blk);
            emit_lda_dp(c, idp);
            emit_alu_imm16(c, ALU_CMP, (uint16_t)jt->num_entries);
            emit_cond_blk(c, OP_BCS, def_b);
            emit_asl_a(c);
            emit_tax(c);
            if (c->out) {
                fprintf(c->out, "\tJMP (.LF%u_JT%u,X)\n", c->cur_fn_idx, jtid);
                fprintf(c->out, ".LF%u_JT%u:\n", c->cur_fn_idx, jtid);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(c->out, "\t.short .LF%u_B%u\n", c->cur_fn_idx, redir_blk(c, jt->targets[k]));
                }
            } else {
                uint64_t jt_base = cur_pos(c) + 3u;
                emit_b(c, 0x7Cu);
                uint64_t op_p = cur_pos(c);
                emit_u16_le(c, 0u);
                add_fixup(c, M16_FIX_ABS16_OFF, op_p, 0u, (int64_t)(jt_base - c->fn_start));
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t ep = cur_pos(c);
                    emit_u16_le(c, 0u);
                    add_fixup(c, M16_FIX_ABS16_BLK, ep, redir_blk(c, jt->targets[k]), 0);
                }
            }
            y_reset(c);
            return;
        }

        case MI_AVR_ATOMIC_LD:
            emit_php(c);
            emit_sei(c);
            emit_load_mem(c, mos65_zp_lo(ins->ops[0].u.preg), ins->ops[1].u.preg, 0, ins->width);
            emit_plp(c);
            return;

        case MI_AVR_ATOMIC_ST:
            emit_php(c);
            emit_sei(c);
            emit_store_mem(c, mos65_zp_lo(ins->ops[0].u.preg), ins->ops[1].u.preg, 0, ins->width);
            emit_plp(c);
            return;

        case MI_AVR_ATOMIC_RMW: {
            uint8_t w   = ins->width;
            uint8_t d   = mos65_zp_lo(ins->ops[0].u.preg);
            MPReg   ptr = ins->ops[1].u.preg;
            uint8_t v   = mos65_zp_lo(ins->ops[2].u.preg);
            uint8_t n   = MOS65_ZP_TMP0;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            emit_php(c);
            emit_sei(c);
            emit_load_mem(c, d, ptr, 0, w);

            switch (rop) {
                case PIR_RMW_ADD:
                    emit_clc(c); emit_lda_dp(c, d); emit_alu_dp(c, ALU_ADC, v); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_SUB:
                    emit_sec(c); emit_lda_dp(c, d); emit_alu_dp(c, ALU_SBC, v); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_AND:
                    emit_lda_dp(c, d); emit_alu_dp(c, ALU_AND, v); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_OR:
                    emit_lda_dp(c, d); emit_alu_dp(c, ALU_ORA, v); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_XOR:
                    emit_lda_dp(c, d); emit_alu_dp(c, ALU_EOR, v); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_NAND:
                    emit_lda_dp(c, d); emit_alu_dp(c, ALU_AND, v);
                    emit_alu_imm16(c, ALU_EOR, 0xFFFFu); emit_sta_dp(c, n);
                    break;
                case PIR_RMW_XCHG:
                    emit_copy_dp(c, n, v);
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    MCond keep_old = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE : MCOND_CS;
                    uint32_t take_old = new_local(c);
                    uint32_t done_l   = new_local(c);
                    emit_cmp_branch_core(c, w, d, false, v, 0u, keep_old, false, take_old);
                    emit_copy_dp(c, n, v);
                    emit_br_local(c, OP_BRA, done_l);
                    emit_local_lbl(c, take_old);
                    emit_copy_dp(c, n, d);
                    emit_local_lbl(c, done_l);
                    break;
                }
            }
            emit_store_mem(c, n, ptr, 0, w);
            emit_plp(c);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            uint8_t w   = ins->width;
            uint8_t o   = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t ok  = mos65_zp_lo(ins->ops[1].u.preg);
            MPReg   ptr = ins->ops[2].u.preg;
            uint8_t exp = mos65_zp_lo(ins->ops[3].u.preg);
            uint8_t des = mos65_zp_lo(ins->ops[4].u.preg);
            uint32_t fail_l = new_local(c);
            uint32_t done_l = new_local(c);

            emit_php(c);
            emit_sei(c);
            emit_load_mem(c, o, ptr, 0, w);
            if (w == 1u) {
                emit_lda_dp(c, o);
                emit_alu_imm16(c, ALU_AND, 0x00FFu);
                emit_sta_dp(c, o);
            }
            emit_cmp_branch_core(c, w, o, false, exp, 0u, MCOND_NE, false, fail_l);
            emit_store_mem(c, des, ptr, 0, w);
            emit_lda_imm16(c, 1u);
            emit_sta_dp(c, ok);
            emit_br_local(c, OP_BRA, done_l);
            emit_local_lbl(c, fail_l);
            emit_stz_dp(c, ok);
            emit_local_lbl(c, done_l);
            emit_plp(c);
            return;
        }

        case MI_AVR_RET:
            emit_rts(c);
            return;

        case MI_AVR_TRAP:
            emit_brk(c);
            return;

        default:
            if (c->out) {
                fprintf(c->out, "\t; unhandled MIR op %u\n\tBRK\n", (unsigned)ins->op);
            } else {
                fprintf(stderr, "mos65816_emit: unsupported MIR opcode %u\n", (unsigned)ins->op);
                c->encode_err = true;
            }
            return;
    }
}

/* =========================================================================
 * Function & Module Emitter Vtable
 * ========================================================================= */

static PirObjSymBind mos65816_bind(PirLinkage l) {
    switch ((unsigned)l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
        default:                return PIR_SYM_LOCAL;
    }
}

static bool mos65816_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    M65816Ctx *c = (M65816Ctx *)em->ctx;
    if (c->out) {
        fputs("\t; Generated by pirc (WDC 65816 native 16-bit mode: M=0, X=0)\n", c->out);
        fputs("\t.text\n", c->out);
    } else {
        uint32_t tsec = pir_obj_get_section(c->obj, PIR_SEC_TEXT, NULL);
        c->obj->secs[tsec].align = 1u;
    }
    return true;
}

static bool mos65816_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    M65816Ctx *c = (M65816Ctx *)em->ctx;
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return true;

    uint32_t *blk_redir = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *est_off   = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    uint64_t *blk_off   = c->obj ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    if (!blk_redir || !est_off || (c->obj && !blk_off)) abort();

    for (uint32_t b = 0u; b < nb; ++b) blk_redir[b] = b;
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t real_cnt = 0u, jmp_tgt = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            real_cnt++;
            if (real_cnt == 1u && blk->insts.data[j].op == MI_AVR_JMP) {
                jmp_tgt = blk->insts.data[j].ops[0].u.block_id;
            }
        }
        if (real_cnt == 1u && jmp_tgt < nb && jmp_tgt != b) {
            blk_redir[b] = jmp_tgt;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t cur = blk_redir[b];
        for (uint32_t step = 0u; step < nb && blk_redir[cur] != cur; ++step) cur = blk_redir[cur];
        blk_redir[b] = cur;
    }

    uint32_t acc = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        est_off[b] = acc;
        if (b > 0u && blk_redir[b] != b) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            acc += mos65816_est_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    est_off[nb] = acc;

    c->cur_fn_idx    = mf->fn_index;
    c->blk_redir     = blk_redir;
    c->blk_est_off   = est_off;
    c->force_long_br = false;

    if (c->out) {
        const PirFunction *fn = mf->pir_fn;
        if (fn->section && fn->section[0]) {
            fprintf(c->out, "\t.section %s,\"ax\",@progbits\n", fn->section);
        } else {
            fputs("\t.text\n", c->out);
        }
        if (fn->linkage == PIR_LINK_EXPORT) {
            fputs("\t.globl ", c->out);
            pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
            fputc('\n', c->out);
        } else if (fn->linkage == PIR_LINK_WEAK) {
            fputs("\t.weak ", c->out);
            pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
            fputc('\n', c->out);
        }
        fputs("\t.type ", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(", @function\n", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(":\n", c->out);

        for (uint32_t b = 0u; b < nb; ++b) {
            if (b > 0u && blk_redir[b] != b) continue;
            c->cur_blk = b;
            y_reset(c);
            if (b > 0u) fprintf(c->out, ".LF%u_B%u:\n", mf->fn_index, b);
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_redir[next_b] != next_b) next_b++;
            const MBlock *blk = &mf->blocks.data[b];
            Mos65TailPlan tp = mos65_plan_block_tail(blk, blk_redir, next_b, nb);
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (tp.skip_last_jmp && j == tp.last_idx) continue;
                bool inv = (tp.invert_br && j == tp.prev_idx);
                emit_mir_inst(c, mf, &blk->insts.data[j], inv, tp.inv_tgt_blk);
            }
        }
        fputs("\t.size ", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(", .-", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputc('\n', c->out);
    } else {
        const PirFunction *fn = mf->pir_fn;
        uint32_t sec = (fn->section && fn->section[0])
                       ? pir_obj_get_custom_section(c->obj, fn->section, true, false, false, false)
                       : pir_obj_get_section(c->obj, PIR_SEC_TEXT, NULL);
        c->cur_sec = sec;
        uint64_t fn_start = c->obj->secs[sec].len;
        c->fn_start = fn_start;

        uint32_t fn_sym = pir_obj_define_sym(c->obj, fn->name, false, sec, fn_start, 0u,
                                             mos65816_bind(fn->linkage), PIR_SYM_FUNC);
        char lfn_name[40];
        snprintf(lfn_name, sizeof(lfn_name), ".Lfn%u", mf->fn_index);
        uint32_t lfn_sym = pir_obj_define_sym(c->obj, lfn_name, true, sec, fn_start, 0u,
                                              PIR_SYM_LOCAL, PIR_SYM_NOTYPE);

        for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
            c->obj->secs[sec].len = fn_start;
            c->fix_len    = 0u;
            c->local_seq  = 0u;
            c->encode_err = false;
            uint32_t rel_base = c->obj->secs[sec].reloc_len;

            for (uint32_t b = 0u; b < nb; ++b) {
                if (b > 0u && blk_redir[b] != b) continue;
                blk_off[b] = cur_pos(c);
                c->cur_blk = b;
                y_reset(c);
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_redir[next_b] != next_b) next_b++;
                const MBlock *blk = &mf->blocks.data[b];
                Mos65TailPlan tp = mos65_plan_block_tail(blk, blk_redir, next_b, nb);
                for (uint32_t j = 0u; j < blk->insts.len && !c->encode_err; ++j) {
                    if (tp.skip_last_jmp && j == tp.last_idx) continue;
                    bool inv = (tp.invert_br && j == tp.prev_idx);
                    emit_mir_inst(c, mf, &blk->insts.data[j], inv, tp.inv_tgt_blk);
                }
            }
            if (c->encode_err) break;

            bool overflow = false;
            for (uint32_t i = 0u; i < c->fix_len; ++i) {
                const M16Fixup *fx = &c->fixups[i];
                if (fx->kind == M16_FIX_REL8_LOCAL) {
                    int64_t d = (int64_t)c->local_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M16_FIX_REL8_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M16_FIX_REL16_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 2u);
                    if (d < -32768 || d > 32767) { c->encode_err = true; break; }
                    uint16_t u = (uint16_t)(int16_t)d;
                    c->obj->secs[sec].data[fx->pos]      = (uint8_t)(u & 0xFFu);
                    c->obj->secs[sec].data[fx->pos + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
                } else if (fx->kind == M16_FIX_ABS16_BLK) {
                    int64_t off_in_fn = (int64_t)(blk_off[fx->target] - fn_start);
                    pir_obj_add_elf_reloc(c->obj, sec, fx->pos, lfn_sym, R_MOS_ADDR16, off_in_fn);
                } else if (fx->kind == M16_FIX_ABS16_OFF) {
                    pir_obj_add_elf_reloc(c->obj, sec, fx->pos, lfn_sym, R_MOS_ADDR16, fx->addend);
                }
            }
            if (!overflow) break;
            c->obj->secs[sec].reloc_len = rel_base;
            c->force_long_br = true;
        }
        pir_obj_set_sym_size(c->obj, fn_sym, c->obj->secs[sec].len - fn_start);
    }

    free(blk_redir);
    free(est_off);
    free(blk_off);
    return !c->encode_err;
}

static bool mos65816_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    M65816Ctx *c = (M65816Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, NULL);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool mos65816_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    M65816Ctx *c = (M65816Ctx *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    free(c);
    em->ctx = NULL;
    return true;
}

static void mos65816_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                         const PirTargetSpec *target) {
    M65816Ctx *c = (M65816Ctx *)calloc(1u, sizeof(M65816Ctx));
    if (!c) abort();
    c->out    = out;
    c->obj    = obj;
    c->target = target;
    em->ctx                = c;
    em->emit_module_header = mos65816_emit_header;
    em->emit_function      = mos65816_emit_function;
    em->emit_globals       = mos65816_emit_globals;
    em->emit_module_footer = mos65816_emit_footer;
}

void pir_mos65816_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    mos65816_emitter_init_common(em, out, NULL, target);
}

void pir_mos65816_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    mos65816_emitter_init_common(em, NULL, obj, target);
}

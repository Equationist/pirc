/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MOS 6502 & WDC 65C02 Unified Assembly + Direct ELF32 Binary Emitter.
 *
 * A single lowering engine drives BOTH text assembly (-S) and direct ELF32
 * binary object emission (-c, EM_MOS=6502, SHT_RELA) so assembly and object
 * codegen are guaranteed 100% identical with zero drift.
 *
 * Mode differences (is_c02 == (target->arch == PIR_ARCH_MOS65C02)):
 *   - 6502  : strictly classic NMOS 6502 opcodes (no STZ/BRA/(zp)/JMP (abs,X)).
 *             Indirect jumps use JMP ($0020) (even ZP address -> immune to NMOS page bug).
 *   - 65C02 : uses STZ zp, BRA rel8, LDA/STA (zp) for disp==0, JMP (tbl,X) for switches.
 *
 * Intra-block Y-register cache eliminates redundant LDY #disp (and turns disp+1 /
 * disp-1 into 1-byte INY / DEY across struct copies, spills, and prolog/epilog saves).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/mos65/mos65_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 6502 / 65C02 branch opcodes */
#define OP_BPL 0x10u
#define OP_BMI 0x30u
#define OP_BVC 0x50u
#define OP_BVS 0x70u
#define OP_BRA 0x80u /* 65C02 only */
#define OP_BCC 0x90u
#define OP_BCS 0xB0u
#define OP_BNE 0xD0u
#define OP_BEQ 0xF0u

/* 6502 ALU base opcodes: ZP = base + 0x05, IMM = base + 0x09 */
#define ALU_ORA 0x00u
#define ALU_AND 0x20u
#define ALU_EOR 0x40u
#define ALU_ADC 0x60u
#define ALU_CMP 0xC0u
#define ALU_SBC 0xE0u

typedef enum {
    M65_FIX_REL8_LOCAL = 0,
    M65_FIX_REL8_BLK,
    M65_FIX_ABS16_BLK,
    M65_FIX_ABS16_OFF
} M65FixKind;

typedef struct {
    M65FixKind kind;
    uint64_t   pos;
    uint32_t   target;
    int64_t    addend;
} M65Fixup;

typedef struct {
    FILE                *out; /* non-NULL => text asm mode */
    PirObj              *obj; /* non-NULL => binary ELF32 mode */
    const PirTargetSpec *target;
    bool                 is_c02;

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

    M65Fixup       *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    /* Intra-block Y index register cache */
    bool            y_valid;
    uint8_t         y_val;
} M6502Ctx;

static void y_reset(M6502Ctx *c) {
    c->y_valid = false;
}

static uint32_t redir_blk(const M6502Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const M6502Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static void emit_b(M6502Ctx *c, uint8_t b) {
    if (c->obj) pir_obj_emit_u8(c->obj, c->cur_sec, b);
}

static void emit_u16_le(M6502Ctx *c, uint16_t v) {
    if (c->obj) {
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(v & 0xFFu));
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)((v >> 8u) & 0xFFu));
    }
}

static uint32_t new_local(M6502Ctx *c) {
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

static void add_fixup(M6502Ctx *c, M65FixKind kind, uint64_t pos, uint32_t target, int64_t addend) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        M65Fixup *nf = (M65Fixup *)realloc(c->fixups, (size_t)nc * sizeof(M65Fixup));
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

static void emit_local_lbl(M6502Ctx *c, uint32_t id) {
    y_reset(c);
    if (c->out) {
        fprintf(c->out, ".Lm%u:\n", id);
    } else {
        c->local_off[id] = cur_pos(c);
    }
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

static bool blk_short_safe(const M6502Ctx *c, uint32_t tb) {
    if (c->force_long_br || !c->blk_est_off) return false;
    int64_t from = (int64_t)c->blk_est_off[c->cur_blk + 1u];
    int64_t to   = (int64_t)c->blk_est_off[tb];
    int64_t d    = to - from;
    return d >= -100 && d <= 100;
}

/* =========================================================================
 * Low-level Dual ASM / ELF32 Instruction Primitives
 * ========================================================================= */

static void op_imp(M6502Ctx *c, const char *mn, uint8_t opc) {
    if (c->out) fprintf(c->out, "\t%s\n", mn);
    else emit_b(c, opc);
}

static void op_imm(M6502Ctx *c, const char *mn, uint8_t opc, uint8_t v) {
    if (c->out) fprintf(c->out, "\t%s #$%02X\n", mn, (unsigned)v);
    else { emit_b(c, opc); emit_b(c, v); }
}

static void op_zp(M6502Ctx *c, const char *mn, uint8_t opc, uint8_t zp) {
    if (c->out) fprintf(c->out, "\t%s $%02X\n", mn, (unsigned)zp);
    else { emit_b(c, opc); emit_b(c, zp); }
}

static void op_indy(M6502Ctx *c, const char *mn, uint8_t opc, uint8_t zp) {
    if (c->out) fprintf(c->out, "\t%s ($%02X),Y\n", mn, (unsigned)zp);
    else { emit_b(c, opc); emit_b(c, zp); }
}

static void op_indzp(M6502Ctx *c, const char *mn, uint8_t opc, uint8_t zp) {
    /* 65C02 only */
    if (c->out) fprintf(c->out, "\t%s ($%02X)\n", mn, (unsigned)zp);
    else { emit_b(c, opc); emit_b(c, zp); }
}

static void emit_clc(M6502Ctx *c)  { op_imp(c, "CLC", 0x18u); }
static void emit_sec(M6502Ctx *c)  { op_imp(c, "SEC", 0x38u); }
static void emit_sei(M6502Ctx *c)  { op_imp(c, "SEI", 0x78u); }
static void emit_php(M6502Ctx *c)  { op_imp(c, "PHP", 0x08u); }
static void emit_plp(M6502Ctx *c)  { op_imp(c, "PLP", 0x28u); }
static void emit_tax(M6502Ctx *c)  { op_imp(c, "TAX", 0xAAu); }
static void emit_dex(M6502Ctx *c)  { op_imp(c, "DEX", 0xCAu); }
static void emit_iny(M6502Ctx *c)  { op_imp(c, "INY", 0xC8u); if (c->y_valid) c->y_val = (uint8_t)(c->y_val + 1u); }
static void emit_dey(M6502Ctx *c)  { op_imp(c, "DEY", 0x88u); if (c->y_valid) c->y_val = (uint8_t)(c->y_val - 1u); }
static void emit_asl_a(M6502Ctx *c){ op_imp(c, "ASL A", 0x0Au); }
static void emit_lsr_a(M6502Ctx *c){ op_imp(c, "LSR A", 0x4Au); }
static void emit_rol_a(M6502Ctx *c){ op_imp(c, "ROL A", 0x2Au); }
static void emit_ror_a(M6502Ctx *c){ op_imp(c, "ROR A", 0x6Au); }
static void emit_rts(M6502Ctx *c)  { op_imp(c, "RTS", 0x60u); }
static void emit_brk(M6502Ctx *c)  { op_imp(c, "BRK", 0x00u); }

static void emit_lda_imm(M6502Ctx *c, uint8_t v) { op_imm(c, "LDA", 0xA9u, v); }
static void emit_ldx_imm(M6502Ctx *c, uint8_t v) { op_imm(c, "LDX", 0xA2u, v); }
static void emit_cpx_imm(M6502Ctx *c, uint8_t v) { op_imm(c, "CPX", 0xE0u, v); }

static void emit_ldy_imm(M6502Ctx *c, uint8_t v) {
    if (c->y_valid) {
        if (c->y_val == v) return;
        if ((uint8_t)(c->y_val + 1u) == v) { emit_iny(c); return; }
        if ((uint8_t)(c->y_val - 1u) == v) { emit_dey(c); return; }
    }
    op_imm(c, "LDY", 0xA0u, v);
    c->y_valid = true;
    c->y_val   = v;
}

static void emit_lda_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "LDA", 0xA5u, zp); }
static void emit_sta_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "STA", 0x85u, zp); }
static void emit_stx_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "STX", 0x86u, zp); }
static void emit_inc_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "INC", 0xE6u, zp); }
static void emit_dec_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "DEC", 0xC6u, zp); }
static void emit_asl_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "ASL", 0x06u, zp); }
static void emit_lsr_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "LSR", 0x46u, zp); }
static void emit_rol_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "ROL", 0x26u, zp); }
static void emit_ror_zp(M6502Ctx *c, uint8_t zp) { op_zp(c, "ROR", 0x66u, zp); }

static void emit_zero_zp(M6502Ctx *c, uint8_t zp) {
    if (c->is_c02) {
        op_zp(c, "STZ", 0x64u, zp);
    } else {
        emit_lda_imm(c, 0u);
        emit_sta_zp(c, zp);
    }
}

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

static void emit_alu_zp(M6502Ctx *c, uint8_t base, uint8_t zp) {
    op_zp(c, alu_mnem(base), (uint8_t)(base + 0x05u), zp);
}

static void emit_alu_imm(M6502Ctx *c, uint8_t base, uint8_t imm) {
    op_imm(c, alu_mnem(base), (uint8_t)(base + 0x09u), imm);
}

static void emit_lda_indy(M6502Ctx *c, uint8_t zp)  { op_indy(c, "LDA", 0xB1u, zp); }
static void emit_sta_indy(M6502Ctx *c, uint8_t zp)  { op_indy(c, "STA", 0x91u, zp); }
static void emit_lda_indzp(M6502Ctx *c, uint8_t zp) { op_indzp(c, "LDA", 0xB2u, zp); }
static void emit_sta_indzp(M6502Ctx *c, uint8_t zp) { op_indzp(c, "STA", 0x92u, zp); }

static void emit_br_local(M6502Ctx *c, uint8_t op, uint32_t lbl) {
    if (c->out) {
        fprintf(c->out, "\t%s .Lm%u\n", br_mnem(op), lbl);
    } else {
        emit_b(c, op);
        uint64_t p = cur_pos(c);
        emit_b(c, 0u);
        add_fixup(c, M65_FIX_REL8_LOCAL, p, lbl, 0);
    }
}

static void emit_jmp_blk(M6502Ctx *c, uint32_t tb) {
    if (c->is_c02 && blk_short_safe(c, tb)) {
        if (c->out) {
            fprintf(c->out, "\tBRA .LF%u_B%u\n", c->cur_fn_idx, tb);
        } else {
            emit_b(c, OP_BRA);
            uint64_t p = cur_pos(c);
            emit_b(c, 0u);
            add_fixup(c, M65_FIX_REL8_BLK, p, tb, 0);
        }
        return;
    }
    if (c->out) {
        fprintf(c->out, "\tJMP .LF%u_B%u\n", c->cur_fn_idx, tb);
    } else {
        emit_b(c, 0x4Cu);
        uint64_t p = cur_pos(c);
        emit_u16_le(c, 0u);
        add_fixup(c, M65_FIX_ABS16_BLK, p, tb, 0);
    }
}

static void emit_cond_blk(M6502Ctx *c, uint8_t op, uint32_t tb) {
    if (blk_short_safe(c, tb)) {
        if (c->out) {
            fprintf(c->out, "\t%s .LF%u_B%u\n", br_mnem(op), c->cur_fn_idx, tb);
        } else {
            emit_b(c, op);
            uint64_t p = cur_pos(c);
            emit_b(c, 0u);
            add_fixup(c, M65_FIX_REL8_BLK, p, tb, 0);
        }
    } else {
        uint32_t skip = new_local(c);
        emit_br_local(c, invert_br_op(op), skip);
        if (c->out) {
            fprintf(c->out, "\tJMP .LF%u_B%u\n", c->cur_fn_idx, tb);
        } else {
            emit_b(c, 0x4Cu);
            uint64_t p = cur_pos(c);
            emit_u16_le(c, 0u);
            add_fixup(c, M65_FIX_ABS16_BLK, p, tb, 0);
        }
        emit_local_lbl(c, skip);
    }
}

static void emit_jsr_sym(M6502Ctx *c, const char *name) {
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

static void emit_lda_sym_byte(M6502Ctx *c, const char *name, int64_t off, bool hi) {
    if (c->out) {
        fprintf(c->out, "\tLDA #%c", hi ? '>' : '<');
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        if (off > 0) fprintf(c->out, "+%lld", (long long)off);
        else if (off < 0) fprintf(c->out, "%lld", (long long)off);
        fputc('\n', c->out);
    } else {
        emit_b(c, 0xA9u);
        uint64_t p = cur_pos(c);
        emit_b(c, 0u);
        uint32_t si = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, p, si,
                              hi ? R_MOS_ADDR16_HI : R_MOS_ADDR16_LO, off);
    }
}

static void emit_jmp_ind_ptr(M6502Ctx *c) {
    /* JMP ($0020) — even ZP address, immune to NMOS 6502 page-boundary bug */
    if (c->out) {
        fprintf(c->out, "\tJMP ($%04X)\n", (unsigned)MOS65_ZP_PTR);
    } else {
        emit_b(c, 0x6Cu);
        emit_u16_le(c, (uint16_t)MOS65_ZP_PTR);
    }
}

/* =========================================================================
 * Compound Helpers (SP adjust, Memory Access, Comparisons, Shifts)
 * ========================================================================= */

static void emit_add_zp_imm16(M6502Ctx *c, uint8_t dlo, uint8_t alo, uint16_t imm) {
    uint8_t lo = (uint8_t)(imm & 0xFFu);
    uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
    if (imm == 0u) {
        if (dlo != alo) {
            emit_lda_zp(c, alo);
            emit_sta_zp(c, dlo);
            emit_lda_zp(c, (uint8_t)(alo + 1u));
            emit_sta_zp(c, (uint8_t)(dlo + 1u));
        }
        return;
    }
    if (dlo == alo && imm == 1u) {
        uint32_t skip = new_local(c);
        emit_inc_zp(c, dlo);
        emit_br_local(c, OP_BNE, skip);
        emit_inc_zp(c, (uint8_t)(dlo + 1u));
        emit_local_lbl(c, skip);
        return;
    }
    if (dlo == alo && imm == 0xFFFFu) {
        uint32_t skip = new_local(c);
        emit_lda_zp(c, dlo);
        emit_br_local(c, OP_BNE, skip);
        emit_dec_zp(c, (uint8_t)(dlo + 1u));
        emit_local_lbl(c, skip);
        emit_dec_zp(c, dlo);
        return;
    }
    if (lo == 0u) {
        if (dlo != alo) {
            emit_lda_zp(c, alo);
            emit_sta_zp(c, dlo);
        }
        emit_clc(c);
        emit_lda_zp(c, (uint8_t)(alo + 1u));
        emit_alu_imm(c, ALU_ADC, hi);
        emit_sta_zp(c, (uint8_t)(dlo + 1u));
        return;
    }
    emit_clc(c);
    emit_lda_zp(c, alo);
    emit_alu_imm(c, ALU_ADC, lo);
    emit_sta_zp(c, dlo);
    emit_lda_zp(c, (uint8_t)(alo + 1u));
    emit_alu_imm(c, ALU_ADC, hi);
    emit_sta_zp(c, (uint8_t)(dlo + 1u));
}

/* Prepare ZP pointer & byte offset for [base + disp] access. */
static void prep_mem_addr(M6502Ctx *c, MPReg base, int16_t disp, uint8_t w,
                          uint8_t *out_zp, uint8_t *out_off) {
    if (disp >= 0 && (int32_t)disp + (int32_t)w <= 256) {
        *out_zp  = mos65_zp_lo(base);
        *out_off = (uint8_t)disp;
    } else {
        emit_add_zp_imm16(c, MOS65_ZP_PTR, mos65_zp_lo(base), (uint16_t)disp);
        *out_zp  = MOS65_ZP_PTR;
        *out_off = 0u;
    }
}

static void emit_load_mem(M6502Ctx *c, uint8_t dlo, MPReg base, int16_t disp, uint8_t w) {
    uint8_t ptr_zp = 0u, off = 0u;
    prep_mem_addr(c, base, disp, w, &ptr_zp, &off);
    if (w == 1u) {
        if (off == 0u && c->is_c02) {
            emit_lda_indzp(c, ptr_zp);
        } else {
            emit_ldy_imm(c, off);
            emit_lda_indy(c, ptr_zp);
        }
        emit_sta_zp(c, dlo);
        return;
    }
    bool alias = (dlo == ptr_zp);
    if (off == 0u && c->is_c02) {
        emit_lda_indzp(c, ptr_zp);
        if (alias) emit_tax(c);
        else       emit_sta_zp(c, dlo);
        emit_ldy_imm(c, 1u);
        emit_lda_indy(c, ptr_zp);
        emit_sta_zp(c, (uint8_t)(dlo + 1u));
        if (alias) emit_stx_zp(c, dlo);
        return;
    }
    emit_ldy_imm(c, off);
    emit_lda_indy(c, ptr_zp);
    if (alias) emit_tax(c);
    else       emit_sta_zp(c, dlo);
    emit_iny(c);
    emit_lda_indy(c, ptr_zp);
    emit_sta_zp(c, (uint8_t)(dlo + 1u));
    if (alias) emit_stx_zp(c, dlo);
}

static void emit_store_mem(M6502Ctx *c, uint8_t slo, MPReg base, int16_t disp, uint8_t w) {
    uint8_t ptr_zp = 0u, off = 0u;
    prep_mem_addr(c, base, disp, w, &ptr_zp, &off);
    if (w == 1u) {
        if (off == 0u && c->is_c02) {
            emit_lda_zp(c, slo);
            emit_sta_indzp(c, ptr_zp);
        } else {
            emit_ldy_imm(c, off);
            emit_lda_zp(c, slo);
            emit_sta_indy(c, ptr_zp);
        }
        return;
    }
    if (off == 0u && c->is_c02) {
        emit_lda_zp(c, slo);
        emit_sta_indzp(c, ptr_zp);
        emit_ldy_imm(c, 1u);
        emit_lda_zp(c, (uint8_t)(slo + 1u));
        emit_sta_indy(c, ptr_zp);
        return;
    }
    emit_ldy_imm(c, off);
    emit_lda_zp(c, slo);
    emit_sta_indy(c, ptr_zp);
    emit_iny(c);
    emit_lda_zp(c, (uint8_t)(slo + 1u));
    emit_sta_indy(c, ptr_zp);
}

/* Signed comparison helper: after SEC; SBC sets N and V, compute N^V into N flag. */
static void emit_signed_nv_to_n(M6502Ctx *c) {
    uint32_t no_ovf = new_local(c);
    emit_br_local(c, OP_BVC, no_ovf);
    emit_alu_imm(c, ALU_EOR, 0x80u);
    emit_local_lbl(c, no_ovf);
}

/* Emit signed/unsigned comparison of (alo vs blo/imm) -> branch to target (block or local). */
static void emit_cmp_branch_core(M6502Ctx *c, uint8_t w, uint8_t alo,
                                 bool rhs_is_imm, uint8_t blo, uint16_t raw_imm,
                                 MCond cc, bool tgt_is_blk, uint32_t tgt) {
    if (rhs_is_imm) {
        MCond ncc = cc;
        uint16_t imm = 0u;
        Mos65CmpKind kind = mos65_norm_cmp_imm(cc, w, raw_imm, &ncc, &imm);
        if (kind == MOS65_CMP_ALWAYS_TRUE) {
            if (tgt_is_blk) emit_jmp_blk(c, tgt);
            else if (c->is_c02) emit_br_local(c, OP_BRA, tgt);
            else { emit_clc(c); emit_br_local(c, OP_BCC, tgt); }
            return;
        }
        if (kind == MOS65_CMP_ALWAYS_FALSE) return;
        cc = ncc;
        raw_imm = imm;
    } else {
        if (cc == MCOND_GT) { uint8_t t = alo; alo = blo; blo = t; cc = MCOND_LT; }
        else if (cc == MCOND_LE) { uint8_t t = alo; alo = blo; blo = t; cc = MCOND_GE; }
        else if (cc == MCOND_HI) { uint8_t t = alo; alo = blo; blo = t; cc = MCOND_CC; }
        else if (cc == MCOND_LS) { uint8_t t = alo; alo = blo; blo = t; cc = MCOND_CS; }
    }

    /* Fast sign-bit test for <s 0 and >=s 0 */
    if (rhs_is_imm && raw_imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        emit_lda_zp(c, (w == 1u) ? alo : (uint8_t)(alo + 1u));
        uint8_t bop = (cc == MCOND_LT) ? OP_BMI : OP_BPL;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }

    /* Fast zero test for == 0 and != 0 */
    if (rhs_is_imm && raw_imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        emit_lda_zp(c, alo);
        if (w == 2u) emit_alu_zp(c, ALU_ORA, (uint8_t)(alo + 1u));
        uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : OP_BNE;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }

    uint8_t imm_lo = (uint8_t)(raw_imm & 0xFFu);
    uint8_t imm_hi = (uint8_t)((raw_imm >> 8u) & 0xFFu);

    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            emit_lda_zp(c, alo);
            if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_lo);
            else            emit_alu_zp(c, ALU_CMP, blo);
            uint8_t bop = (cc == MCOND_EQ) ? OP_BEQ : OP_BNE;
            if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
            else            emit_br_local(c, bop, tgt);
            return;
        }
        if (cc == MCOND_NE) {
            emit_lda_zp(c, alo);
            if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_lo);
            else            emit_alu_zp(c, ALU_CMP, blo);
            if (tgt_is_blk) emit_cond_blk(c, OP_BNE, tgt);
            else            emit_br_local(c, OP_BNE, tgt);
            emit_lda_zp(c, (uint8_t)(alo + 1u));
            if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_hi);
            else            emit_alu_zp(c, ALU_CMP, (uint8_t)(blo + 1u));
            if (tgt_is_blk) emit_cond_blk(c, OP_BNE, tgt);
            else            emit_br_local(c, OP_BNE, tgt);
            return;
        }
        /* EQ (width 2) */
        uint32_t neq = new_local(c);
        emit_lda_zp(c, alo);
        if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_lo);
        else            emit_alu_zp(c, ALU_CMP, blo);
        emit_br_local(c, OP_BNE, neq);
        emit_lda_zp(c, (uint8_t)(alo + 1u));
        if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_hi);
        else            emit_alu_zp(c, ALU_CMP, (uint8_t)(blo + 1u));
        if (tgt_is_blk) emit_cond_blk(c, OP_BEQ, tgt);
        else            emit_br_local(c, OP_BEQ, tgt);
        emit_local_lbl(c, neq);
        return;
    }

    if (cc == MCOND_CC || cc == MCOND_CS) {
        emit_lda_zp(c, alo);
        if (rhs_is_imm) emit_alu_imm(c, ALU_CMP, imm_lo);
        else            emit_alu_zp(c, ALU_CMP, blo);
        if (w == 2u) {
            emit_lda_zp(c, (uint8_t)(alo + 1u));
            if (rhs_is_imm) emit_alu_imm(c, ALU_SBC, imm_hi);
            else            emit_alu_zp(c, ALU_SBC, (uint8_t)(blo + 1u));
        }
        uint8_t bop = (cc == MCOND_CC) ? OP_BCC : OP_BCS;
        if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
        else            emit_br_local(c, bop, tgt);
        return;
    }

    /* Signed LT / GE: SEC; SBC sets N & V; BVC +2; EOR #$80 sets N = N ^ V. */
    emit_sec(c);
    emit_lda_zp(c, alo);
    if (rhs_is_imm) emit_alu_imm(c, ALU_SBC, imm_lo);
    else            emit_alu_zp(c, ALU_SBC, blo);
    if (w == 2u) {
        emit_lda_zp(c, (uint8_t)(alo + 1u));
        if (rhs_is_imm) emit_alu_imm(c, ALU_SBC, imm_hi);
        else            emit_alu_zp(c, ALU_SBC, (uint8_t)(blo + 1u));
    }
    emit_signed_nv_to_n(c);
    uint8_t bop = (cc == MCOND_LT) ? OP_BMI : OP_BPL;
    if (tgt_is_blk) emit_cond_blk(c, bop, tgt);
    else            emit_br_local(c, bop, tgt);
}

static void emit_copy_zp(M6502Ctx *c, uint8_t dlo, uint8_t slo, uint8_t w) {
    if (dlo == slo) return;
    emit_lda_zp(c, slo);
    emit_sta_zp(c, dlo);
    if (w == 2u) {
        emit_lda_zp(c, (uint8_t)(slo + 1u));
        emit_sta_zp(c, (uint8_t)(dlo + 1u));
    }
}

/* =========================================================================
 * MIR Instruction Lowering
 * ========================================================================= */

static void emit_mir_inst(M6502Ctx *c, const MFunc *mf, const MInst *ins,
                          bool invert_br, uint32_t inv_tgt_blk) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint16_t v  = (uint16_t)ins->ops[1].u.imm;
            uint8_t lo  = (uint8_t)(v & 0xFFu);
            uint8_t hi  = (uint8_t)((v >> 8u) & 0xFFu);
            if (lo == 0u) emit_zero_zp(c, dlo);
            else { emit_lda_imm(c, lo); emit_sta_zp(c, dlo); }
            if (ins->width == 2u) {
                if (hi == 0u) emit_zero_zp(c, (uint8_t)(dlo + 1u));
                else if (hi == lo) emit_sta_zp(c, (uint8_t)(dlo + 1u));
                else { emit_lda_imm(c, hi); emit_sta_zp(c, (uint8_t)(dlo + 1u)); }
            }
            return;
        }

        case MI_AVR_MOV:
        case MI_COPY:
            emit_copy_zp(c, mos65_zp_lo(ins->ops[0].u.preg),
                         mos65_zp_lo(ins->ops[1].u.preg), ins->width);
            return;

        case MI_AVR_SYM_ADDR: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            const char *name = ins->ops[1].u.sym.name;
            int64_t off      = ins->ops[1].u.sym.offset;
            emit_lda_sym_byte(c, name, off, false);
            emit_sta_zp(c, dlo);
            emit_lda_sym_byte(c, name, off, true);
            emit_sta_zp(c, (uint8_t)(dlo + 1u));
            return;
        }

        case MI_AVR_ZEXT8: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t slo = mos65_zp_lo(ins->ops[1].u.preg);
            if (dlo != slo) {
                emit_lda_zp(c, slo);
                emit_sta_zp(c, dlo);
            }
            emit_zero_zp(c, (uint8_t)(dlo + 1u));
            return;
        }

        case MI_AVR_SEXT8: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t slo = mos65_zp_lo(ins->ops[1].u.preg);
            uint32_t neg = new_local(c);
            emit_lda_zp(c, slo);
            if (dlo != slo) emit_sta_zp(c, dlo);
            emit_alu_imm(c, ALU_ORA, 0x7Fu);
            emit_br_local(c, OP_BMI, neg);
            emit_lda_imm(c, 0u);
            emit_local_lbl(c, neg);
            emit_sta_zp(c, (uint8_t)(dlo + 1u));
            return;
        }

        case MI_AVR_IN_SP:
            emit_copy_zp(c, mos65_zp_lo(ins->ops[0].u.preg), mos65_zp_lo(MOS65_SP), 2u);
            return;

        case MI_AVR_OUT_SP:
            emit_copy_zp(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(ins->ops[0].u.preg), 2u);
            return;

        case MI_AVR_ADJ_SP:
            emit_add_zp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP),
                              (uint16_t)(int16_t)ins->ops[0].u.imm);
            return;

        case MI_AVR_PUSH:
            emit_add_zp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP), 0xFFFEu);
            emit_store_mem(c, mos65_zp_lo(ins->ops[0].u.preg), MOS65_SP, 0, 2u);
            return;

        case MI_AVR_POP:
            emit_load_mem(c, mos65_zp_lo(ins->ops[0].u.preg), MOS65_SP, 0, 2u);
            emit_add_zp_imm16(c, mos65_zp_lo(MOS65_SP), mos65_zp_lo(MOS65_SP), 2u);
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
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t blo = mos65_zp_lo(ins->ops[2].u.preg);
            emit_clc(c);
            emit_lda_zp(c, alo);
            emit_alu_zp(c, ALU_ADC, blo);
            emit_sta_zp(c, dlo);
            if (ins->width == 2u) {
                emit_lda_zp(c, (uint8_t)(alo + 1u));
                emit_alu_zp(c, ALU_ADC, (uint8_t)(blo + 1u));
                emit_sta_zp(c, (uint8_t)(dlo + 1u));
            }
            return;
        }

        case MI_AVR_SUB: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t blo = mos65_zp_lo(ins->ops[2].u.preg);
            emit_sec(c);
            emit_lda_zp(c, alo);
            emit_alu_zp(c, ALU_SBC, blo);
            emit_sta_zp(c, dlo);
            if (ins->width == 2u) {
                emit_lda_zp(c, (uint8_t)(alo + 1u));
                emit_alu_zp(c, ALU_SBC, (uint8_t)(blo + 1u));
                emit_sta_zp(c, (uint8_t)(dlo + 1u));
            }
            return;
        }

        case MI_AVR_ADDI: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t imm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                uint8_t lo = (uint8_t)(imm & 0xFFu);
                if (dlo == alo && lo == 1u) { emit_inc_zp(c, dlo); return; }
                if (dlo == alo && lo == 0xFFu) { emit_dec_zp(c, dlo); return; }
                emit_clc(c);
                emit_lda_zp(c, alo);
                emit_alu_imm(c, ALU_ADC, lo);
                emit_sta_zp(c, dlo);
                return;
            }
            emit_add_zp_imm16(c, dlo, alo, imm);
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            uint8_t base = (ins->op == MI_AVR_AND) ? ALU_AND
                         : (ins->op == MI_AVR_OR)  ? ALU_ORA : ALU_EOR;
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t blo = mos65_zp_lo(ins->ops[2].u.preg);
            emit_lda_zp(c, alo);
            emit_alu_zp(c, base, blo);
            emit_sta_zp(c, dlo);
            if (ins->width == 2u) {
                emit_lda_zp(c, (uint8_t)(alo + 1u));
                emit_alu_zp(c, base, (uint8_t)(blo + 1u));
                emit_sta_zp(c, (uint8_t)(dlo + 1u));
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            uint8_t nbytes = (ins->width == 1u) ? 1u : 2u;
            for (uint8_t bi = 0u; bi < nbytes; ++bi) {
                uint8_t db = (uint8_t)(dlo + bi);
                uint8_t ab = (uint8_t)(alo + bi);
                uint8_t ib = (uint8_t)((imm >> (bi * 8u)) & 0xFFu);
                if (ins->op == MI_AVR_ANDI) {
                    if (ib == 0x00u) emit_zero_zp(c, db);
                    else if (ib == 0xFFu) { if (db != ab) { emit_lda_zp(c, ab); emit_sta_zp(c, db); } }
                    else { emit_lda_zp(c, ab); emit_alu_imm(c, ALU_AND, ib); emit_sta_zp(c, db); }
                } else if (ins->op == MI_AVR_ORI) {
                    if (ib == 0x00u) { if (db != ab) { emit_lda_zp(c, ab); emit_sta_zp(c, db); } }
                    else if (ib == 0xFFu) { emit_lda_imm(c, 0xFFu); emit_sta_zp(c, db); }
                    else { emit_lda_zp(c, ab); emit_alu_imm(c, ALU_ORA, ib); emit_sta_zp(c, db); }
                } else {
                    if (ib == 0x00u) { if (db != ab) { emit_lda_zp(c, ab); emit_sta_zp(c, db); } }
                    else { emit_lda_zp(c, ab); emit_alu_imm(c, ALU_EOR, ib); emit_sta_zp(c, db); }
                }
            }
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint8_t w   = ins->width;
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            uint32_t s  = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (s == 0u) {
                emit_copy_zp(c, dlo, alo, w);
                return;
            }
            if (w == 1u) {
                emit_lda_zp(c, alo);
                if (ins->op == MI_AVR_SHLI) {
                    for (uint32_t i = 0u; i < s; ++i) emit_asl_a(c);
                } else if (ins->op == MI_AVR_SHRI) {
                    for (uint32_t i = 0u; i < s; ++i) emit_lsr_a(c);
                } else {
                    for (uint32_t i = 0u; i < s; ++i) {
                        emit_alu_imm(c, ALU_CMP, 0x80u);
                        emit_ror_a(c);
                    }
                }
                emit_sta_zp(c, dlo);
                return;
            }
            /* Width 2 fast paths */
            if (s == 8u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_lda_zp(c, alo);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                    emit_zero_zp(c, dlo);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    emit_sta_zp(c, dlo);
                    emit_zero_zp(c, (uint8_t)(dlo + 1u));
                } else {
                    uint32_t neg = new_local(c);
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    emit_sta_zp(c, dlo);
                    emit_alu_imm(c, ALU_ORA, 0x7Fu);
                    emit_br_local(c, OP_BMI, neg);
                    emit_lda_imm(c, 0u);
                    emit_local_lbl(c, neg);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                }
                return;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_lda_zp(c, alo);
                    emit_lsr_a(c);
                    emit_lda_imm(c, 0u);
                    emit_ror_a(c);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                    emit_zero_zp(c, dlo);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    emit_asl_a(c);
                    emit_lda_imm(c, 0u);
                    emit_rol_a(c);
                    emit_sta_zp(c, dlo);
                    emit_zero_zp(c, (uint8_t)(dlo + 1u));
                } else {
                    uint32_t neg = new_local(c);
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    emit_alu_imm(c, ALU_ORA, 0x7Fu);
                    emit_br_local(c, OP_BMI, neg);
                    emit_lda_imm(c, 0u);
                    emit_local_lbl(c, neg);
                    emit_sta_zp(c, dlo);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                }
                return;
            }
            if (s > 8u) {
                uint32_t rem = s - 8u;
                if (ins->op == MI_AVR_SHLI) {
                    emit_lda_zp(c, alo);
                    for (uint32_t i = 0u; i < rem; ++i) emit_asl_a(c);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                    emit_zero_zp(c, dlo);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    for (uint32_t i = 0u; i < rem; ++i) emit_lsr_a(c);
                    emit_sta_zp(c, dlo);
                    emit_zero_zp(c, (uint8_t)(dlo + 1u));
                } else {
                    uint32_t neg = new_local(c);
                    emit_lda_zp(c, (uint8_t)(alo + 1u));
                    for (uint32_t i = 0u; i < rem; ++i) {
                        emit_alu_imm(c, ALU_CMP, 0x80u);
                        emit_ror_a(c);
                    }
                    emit_sta_zp(c, dlo);
                    emit_alu_imm(c, ALU_ORA, 0x7Fu);
                    emit_br_local(c, OP_BMI, neg);
                    emit_lda_imm(c, 0u);
                    emit_local_lbl(c, neg);
                    emit_sta_zp(c, (uint8_t)(dlo + 1u));
                }
                return;
            }
            /* 1 <= s <= 7 */
            emit_copy_zp(c, dlo, alo, 2u);
            if (s <= 2u) {
                for (uint32_t i = 0u; i < s; ++i) {
                    if (ins->op == MI_AVR_SHLI) {
                        emit_asl_zp(c, dlo);
                        emit_rol_zp(c, (uint8_t)(dlo + 1u));
                    } else if (ins->op == MI_AVR_SHRI) {
                        emit_lsr_zp(c, (uint8_t)(dlo + 1u));
                        emit_ror_zp(c, dlo);
                    } else {
                        emit_lda_zp(c, (uint8_t)(dlo + 1u));
                        emit_alu_imm(c, ALU_CMP, 0x80u);
                        emit_ror_zp(c, (uint8_t)(dlo + 1u));
                        emit_ror_zp(c, dlo);
                    }
                }
            } else {
                uint32_t lp = new_local(c);
                emit_ldx_imm(c, (uint8_t)s);
                emit_local_lbl(c, lp);
                if (ins->op == MI_AVR_SHLI) {
                    emit_asl_zp(c, dlo);
                    emit_rol_zp(c, (uint8_t)(dlo + 1u));
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_lsr_zp(c, (uint8_t)(dlo + 1u));
                    emit_ror_zp(c, dlo);
                } else {
                    emit_lda_zp(c, (uint8_t)(dlo + 1u));
                    emit_alu_imm(c, ALU_CMP, 0x80u);
                    emit_ror_zp(c, (uint8_t)(dlo + 1u));
                    emit_ror_zp(c, dlo);
                }
                emit_dex(c);
                emit_br_local(c, OP_BNE, lp);
            }
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            uint8_t w    = ins->width;
            uint8_t dlo  = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo  = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t blo  = mos65_zp_lo(ins->ops[2].u.preg);
            uint8_t mask = (w == 1u) ? 7u : 15u;
            uint32_t lp  = new_local(c);
            uint32_t dn  = new_local(c);
            /* Read shift count into X FIRST so d==b aliasing is safe! */
            emit_lda_zp(c, blo);
            emit_alu_imm(c, ALU_AND, mask);
            emit_tax(c);
            emit_copy_zp(c, dlo, alo, w);
            emit_cpx_imm(c, 0u);
            emit_br_local(c, OP_BEQ, dn);
            emit_local_lbl(c, lp);
            if (w == 1u) {
                if (ins->op == MI_AVR_SHL) {
                    emit_asl_zp(c, dlo);
                } else if (ins->op == MI_AVR_SHR) {
                    emit_lsr_zp(c, dlo);
                } else {
                    emit_lda_zp(c, dlo);
                    emit_alu_imm(c, ALU_CMP, 0x80u);
                    emit_ror_zp(c, dlo);
                }
            } else {
                if (ins->op == MI_AVR_SHL) {
                    emit_asl_zp(c, dlo);
                    emit_rol_zp(c, (uint8_t)(dlo + 1u));
                } else if (ins->op == MI_AVR_SHR) {
                    emit_lsr_zp(c, (uint8_t)(dlo + 1u));
                    emit_ror_zp(c, dlo);
                } else {
                    emit_lda_zp(c, (uint8_t)(dlo + 1u));
                    emit_alu_imm(c, ALU_CMP, 0x80u);
                    emit_ror_zp(c, (uint8_t)(dlo + 1u));
                    emit_ror_zp(c, dlo);
                }
            }
            emit_dex(c);
            emit_br_local(c, OP_BNE, lp);
            emit_local_lbl(c, dn);
            return;
        }

        case MI_AVR_CMP_SET: {
            uint8_t dlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t alo = mos65_zp_lo(ins->ops[1].u.preg);
            bool is_imm = (ins->ops[2].kind == MOP_IMM);
            uint8_t blo = is_imm ? 0u : mos65_zp_lo(ins->ops[2].u.preg);
            uint16_t iv = is_imm ? (uint16_t)ins->ops[2].u.imm : 0u;
            MCond cc    = ins->ops[3].u.cond;

            if (is_imm) {
                MCond ncc = cc;
                uint16_t nimm = 0u;
                Mos65CmpKind kind = mos65_norm_cmp_imm(cc, ins->width, iv, &ncc, &nimm);
                if (kind == MOS65_CMP_ALWAYS_TRUE) {
                    emit_lda_imm(c, 1u);
                    emit_sta_zp(c, dlo);
                    emit_zero_zp(c, (uint8_t)(dlo + 1u));
                    return;
                }
                if (kind == MOS65_CMP_ALWAYS_FALSE) {
                    emit_zero_zp(c, dlo);
                    emit_zero_zp(c, (uint8_t)(dlo + 1u));
                    return;
                }
                cc = ncc;
                iv = nimm;
            }
            uint32_t t_lbl = new_local(c);
            uint32_t d_lbl = new_local(c);
            emit_cmp_branch_core(c, ins->width, alo, is_imm, blo, iv, cc, false, t_lbl);
            emit_zero_zp(c, dlo);
            if (c->is_c02) emit_br_local(c, OP_BRA, d_lbl);
            else { emit_clc(c); emit_br_local(c, OP_BCC, d_lbl); }
            emit_local_lbl(c, t_lbl);
            emit_lda_imm(c, 1u);
            emit_sta_zp(c, dlo);
            emit_local_lbl(c, d_lbl);
            emit_zero_zp(c, (uint8_t)(dlo + 1u));
            return;
        }

        case MI_AVR_SELECT: {
            uint8_t dlo  = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t clo  = mos65_zp_lo(ins->ops[1].u.preg);
            uint8_t tlo  = mos65_zp_lo(ins->ops[2].u.preg);
            uint8_t flo  = mos65_zp_lo(ins->ops[3].u.preg);
            uint8_t w    = ins->width;
            uint32_t fl  = new_local(c);
            uint32_t dn  = new_local(c);
            emit_lda_zp(c, clo);
            emit_br_local(c, OP_BEQ, fl);
            emit_copy_zp(c, dlo, tlo, w);
            if (c->is_c02) emit_br_local(c, OP_BRA, dn);
            else { emit_clc(c); emit_br_local(c, OP_BCC, dn); }
            emit_local_lbl(c, fl);
            emit_copy_zp(c, dlo, flo, w);
            emit_local_lbl(c, dn);
            return;
        }

        case MI_AVR_JMP:
            emit_jmp_blk(c, redir_blk(c, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            uint8_t rlo = mos65_zp_lo(ins->ops[0].u.preg);
            uint32_t tb = invert_br ? inv_tgt_blk : redir_blk(c, ins->ops[1].u.block_id);
            bool want_nz = (ins->op == MI_AVR_BR_NZ) ^ invert_br;
            emit_lda_zp(c, rlo);
            if (ins->width == 2u) emit_alu_zp(c, ALU_ORA, (uint8_t)(rlo + 1u));
            emit_cond_blk(c, want_nz ? OP_BNE : OP_BEQ, tb);
            return;
        }

        case MI_AVR_BR_CMP: {
            uint8_t alo = mos65_zp_lo(ins->ops[0].u.preg);
            bool is_imm = (ins->ops[1].kind == MOP_IMM);
            uint8_t blo = is_imm ? 0u : mos65_zp_lo(ins->ops[1].u.preg);
            uint16_t iv = is_imm ? (uint16_t)ins->ops[1].u.imm : 0u;
            MCond cc    = ins->ops[2].u.cond;
            uint32_t tb = invert_br ? inv_tgt_blk : redir_blk(c, ins->ops[3].u.block_id);
            if (invert_br) cc = mos65_invert_cond(cc);
            emit_cmp_branch_core(c, ins->width, alo, is_imm, blo, iv, cc, true, tb);
            return;
        }

        case MI_AVR_CALL:
            emit_jsr_sym(c, ins->ops[0].u.sym.name);
            return;

        case MI_AVR_ICALL: {
            uint8_t fn_lo = mos65_zp_lo(ins->ops[0].u.preg);
            emit_copy_zp(c, MOS65_ZP_PTR, fn_lo, 2u);
            emit_jsr_sym(c, "__mos65_icall");
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint8_t ilo = mos65_zp_lo(idx);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(c, jt->default_blk);
            /* Bounds check: if idx_hi != 0 || idx_lo >= num_entries -> default */
            emit_lda_zp(c, (uint8_t)(ilo + 1u));
            emit_cond_blk(c, OP_BNE, def_b);
            emit_lda_zp(c, ilo);
            emit_alu_imm(c, ALU_CMP, (uint8_t)(jt->num_entries & 0xFFu));
            emit_cond_blk(c, OP_BCS, def_b);
            emit_asl_a(c);
            emit_tax(c);
            if (c->is_c02) {
                /* 65C02: JMP (.Ljt,X) (3B) directly followed by 2-byte address table! */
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
                    add_fixup(c, M65_FIX_ABS16_OFF, op_p, 0u, (int64_t)(jt_base - c->fn_start));
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint64_t ep = cur_pos(c);
                        emit_u16_le(c, 0u);
                        add_fixup(c, M65_FIX_ABS16_BLK, ep, redir_blk(c, jt->targets[k]), 0);
                    }
                }
            } else {
                /* NMOS 6502: LDA tbl,X; STA $20; LDA tbl+1,X; STA $21; JMP ($0020) (13B) + table */
                if (c->out) {
                    fprintf(c->out, "\tLDA .LF%u_JT%u,X\n", c->cur_fn_idx, jtid);
                    emit_sta_zp(c, MOS65_ZP_PTR);
                    fprintf(c->out, "\tLDA .LF%u_JT%u+1,X\n", c->cur_fn_idx, jtid);
                    emit_sta_zp(c, (uint8_t)(MOS65_ZP_PTR + 1u));
                    emit_jmp_ind_ptr(c);
                    fprintf(c->out, ".LF%u_JT%u:\n", c->cur_fn_idx, jtid);
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        fprintf(c->out, "\t.short .LF%u_B%u\n", c->cur_fn_idx, redir_blk(c, jt->targets[k]));
                    }
                } else {
                    uint64_t jt_base = cur_pos(c) + 13u;
                    emit_b(c, 0xBDu); /* LDA abs,X */
                    uint64_t p1 = cur_pos(c);
                    emit_u16_le(c, 0u);
                    add_fixup(c, M65_FIX_ABS16_OFF, p1, 0u, (int64_t)(jt_base - c->fn_start));
                    emit_sta_zp(c, MOS65_ZP_PTR);
                    emit_b(c, 0xBDu); /* LDA abs+1,X */
                    uint64_t p2 = cur_pos(c);
                    emit_u16_le(c, 0u);
                    add_fixup(c, M65_FIX_ABS16_OFF, p2, 0u, (int64_t)(jt_base + 1u - c->fn_start));
                    emit_sta_zp(c, (uint8_t)(MOS65_ZP_PTR + 1u));
                    emit_jmp_ind_ptr(c);
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint64_t ep = cur_pos(c);
                        emit_u16_le(c, 0u);
                        add_fixup(c, M65_FIX_ABS16_BLK, ep, redir_blk(c, jt->targets[k]), 0);
                    }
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
            uint8_t w    = ins->width;
            uint8_t dlo  = mos65_zp_lo(ins->ops[0].u.preg);
            MPReg   ptr  = ins->ops[1].u.preg;
            uint8_t vlo  = mos65_zp_lo(ins->ops[2].u.preg);
            uint8_t nlo  = MOS65_ZP_TMP0;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            emit_php(c);
            emit_sei(c);
            emit_load_mem(c, dlo, ptr, 0, w);

            switch (rop) {
                case PIR_RMW_ADD:
                    emit_clc(c);
                    emit_lda_zp(c, dlo); emit_alu_zp(c, ALU_ADC, vlo); emit_sta_zp(c, nlo);
                    if (w == 2u) {
                        emit_lda_zp(c, (uint8_t)(dlo + 1u));
                        emit_alu_zp(c, ALU_ADC, (uint8_t)(vlo + 1u));
                        emit_sta_zp(c, (uint8_t)(nlo + 1u));
                    }
                    break;
                case PIR_RMW_SUB:
                    emit_sec(c);
                    emit_lda_zp(c, dlo); emit_alu_zp(c, ALU_SBC, vlo); emit_sta_zp(c, nlo);
                    if (w == 2u) {
                        emit_lda_zp(c, (uint8_t)(dlo + 1u));
                        emit_alu_zp(c, ALU_SBC, (uint8_t)(vlo + 1u));
                        emit_sta_zp(c, (uint8_t)(nlo + 1u));
                    }
                    break;
                case PIR_RMW_AND:
                case PIR_RMW_OR:
                case PIR_RMW_XOR: {
                    uint8_t base = (rop == PIR_RMW_AND) ? ALU_AND
                                 : (rop == PIR_RMW_OR)  ? ALU_ORA : ALU_EOR;
                    emit_lda_zp(c, dlo); emit_alu_zp(c, base, vlo); emit_sta_zp(c, nlo);
                    if (w == 2u) {
                        emit_lda_zp(c, (uint8_t)(dlo + 1u));
                        emit_alu_zp(c, base, (uint8_t)(vlo + 1u));
                        emit_sta_zp(c, (uint8_t)(nlo + 1u));
                    }
                    break;
                }
                case PIR_RMW_NAND:
                    emit_lda_zp(c, dlo); emit_alu_zp(c, ALU_AND, vlo);
                    emit_alu_imm(c, ALU_EOR, 0xFFu); emit_sta_zp(c, nlo);
                    if (w == 2u) {
                        emit_lda_zp(c, (uint8_t)(dlo + 1u));
                        emit_alu_zp(c, ALU_AND, (uint8_t)(vlo + 1u));
                        emit_alu_imm(c, ALU_EOR, 0xFFu);
                        emit_sta_zp(c, (uint8_t)(nlo + 1u));
                    }
                    break;
                case PIR_RMW_XCHG:
                    emit_copy_zp(c, nlo, vlo, w);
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
                    emit_cmp_branch_core(c, w, dlo, false, vlo, 0u, keep_old, false, take_old);
                    emit_copy_zp(c, nlo, vlo, w);
                    if (c->is_c02) emit_br_local(c, OP_BRA, done_l);
                    else { emit_clc(c); emit_br_local(c, OP_BCC, done_l); }
                    emit_local_lbl(c, take_old);
                    emit_copy_zp(c, nlo, dlo, w);
                    emit_local_lbl(c, done_l);
                    break;
                }
            }
            emit_store_mem(c, nlo, ptr, 0, w);
            emit_plp(c);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            uint8_t w    = ins->width;
            uint8_t olo  = mos65_zp_lo(ins->ops[0].u.preg);
            uint8_t klo  = mos65_zp_lo(ins->ops[1].u.preg);
            MPReg   ptr  = ins->ops[2].u.preg;
            uint8_t elo  = mos65_zp_lo(ins->ops[3].u.preg);
            uint8_t dlo  = mos65_zp_lo(ins->ops[4].u.preg);
            uint32_t fail_l = new_local(c);
            uint32_t done_l = new_local(c);

            emit_php(c);
            emit_sei(c);
            emit_load_mem(c, olo, ptr, 0, w);
            if (w == 1u) emit_zero_zp(c, (uint8_t)(olo + 1u));
            emit_cmp_branch_core(c, w, olo, false, elo, 0u, MCOND_NE, false, fail_l);
            emit_store_mem(c, dlo, ptr, 0, w);
            emit_lda_imm(c, 1u);
            emit_sta_zp(c, klo);
            if (c->is_c02) emit_br_local(c, OP_BRA, done_l);
            else { emit_clc(c); emit_br_local(c, OP_BCC, done_l); }
            emit_local_lbl(c, fail_l);
            emit_zero_zp(c, klo);
            emit_local_lbl(c, done_l);
            emit_zero_zp(c, (uint8_t)(klo + 1u));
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
                fprintf(stderr, "mos6502_emit: unsupported MIR opcode %u\n", (unsigned)ins->op);
                c->encode_err = true;
            }
            return;
    }
}

/* =========================================================================
 * Function & Module Emitter Vtable
 * ========================================================================= */

static PirObjSymBind mos65_bind(PirLinkage l) {
    switch ((unsigned)l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
        default:                return PIR_SYM_LOCAL;
    }
}

static bool mos6502_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod;
    M6502Ctx *c = (M6502Ctx *)em->ctx;
    if (c->out) {
        fprintf(c->out, "\t; Generated by pirc (%s)\n",
                target->arch == PIR_ARCH_MOS65C02 ? "WDC 65C02" : "MOS 6502");
        fputs("\t.text\n", c->out);
    } else {
        uint32_t tsec = pir_obj_get_section(c->obj, PIR_SEC_TEXT, NULL);
        c->obj->secs[tsec].align = 1u;
    }
    return true;
}

static bool mos6502_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    M6502Ctx *c = (M6502Ctx *)em->ctx;
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return true;

    /* Compute empty-block redirection table (blocks with only MI_NOP + MI_AVR_JMP). */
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
            acc += mos6502_est_inst_bytes(mf, &blk->insts.data[j]);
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
                                             mos65_bind(fn->linkage), PIR_SYM_FUNC);
        char lfn_name[40];
        snprintf(lfn_name, sizeof(lfn_name), ".Lfn%u", mf->fn_index);
        uint32_t lfn_sym = pir_obj_define_sym(c->obj, lfn_name, true, sec, fn_start, 0u,
                                              PIR_SYM_LOCAL, PIR_SYM_NOTYPE);

        for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
            c->obj->secs[sec].len = fn_start;
            c->fix_len   = 0u;
            c->local_seq = 0u;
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
                const M65Fixup *fx = &c->fixups[i];
                if (fx->kind == M65_FIX_REL8_LOCAL) {
                    int64_t d = (int64_t)c->local_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M65_FIX_REL8_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M65_FIX_ABS16_BLK) {
                    int64_t off_in_fn = (int64_t)(blk_off[fx->target] - fn_start);
                    pir_obj_add_elf_reloc(c->obj, sec, fx->pos, lfn_sym, R_MOS_ADDR16, off_in_fn);
                } else if (fx->kind == M65_FIX_ABS16_OFF) {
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

static bool mos6502_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    M6502Ctx *c = (M6502Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, NULL);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool mos6502_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    M6502Ctx *c = (M6502Ctx *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    free(c);
    em->ctx = NULL;
    return true;
}

static void mos6502_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                        const PirTargetSpec *target) {
    M6502Ctx *c = (M6502Ctx *)calloc(1u, sizeof(M6502Ctx));
    if (!c) abort();
    c->out    = out;
    c->obj    = obj;
    c->target = target;
    c->is_c02 = (target && target->arch == PIR_ARCH_MOS65C02);
    em->ctx                = c;
    em->emit_module_header = mos6502_emit_header;
    em->emit_function      = mos6502_emit_function;
    em->emit_globals       = mos6502_emit_globals;
    em->emit_module_footer = mos6502_emit_footer;
}

void pir_mos6502_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    mos6502_emitter_init_common(em, out, NULL, target);
}

void pir_mos6502_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    mos6502_emitter_init_common(em, NULL, obj, target);
}

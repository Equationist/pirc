/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel 8086 Real Mode Unified Assembly (-S, .code16 AT&T) & Direct ELF32
 * (-c, EM_386 / EF_I8086_REAL / R_386_16 / R_386_PC16) Emitter.
 *
 * Emits strictly authentic Intel 8086 instructions only (zero 80186/286/386
 * opcodes: no push imm, no shl imm!=1, no movzx/movsx/setcc, no jcc rel16,
 * strict 16-bit ModR/M base registers BX/BP/SI/DI only).
 *
 * Register-preservation invariant: no emitter helper ever clobbers a register
 * outside the MIR instruction's explicit def operands (so DI spill-slot
 * promotion and SI/DI scratch live ranges are always preserved).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"
#include "obj/obj_fmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    I86_FIX_REL8_LOCAL = 0,
    I86_FIX_REL8_BLK,
    I86_FIX_REL16_BLK,
    I86_FIX_JT_ADDR
} I86FixKind;

typedef struct {
    I86FixKind kind;
    uint64_t   pos;
    uint32_t   target;
} I86Fixup;

typedef struct {
    FILE                *out;
    PirObj              *obj;
    const PirTargetSpec *target;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            force_long_br;
    bool            encode_err;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    I86Fixup       *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    uint32_t       *jt_syms;
    uint32_t        jt_cnt;
} I8086Ctx;

static uint8_t reg16(MPReg r) { return (uint8_t)((uint32_t)r & 7u); }
static bool    is_addr_reg(uint8_t r) { return r == 3u || r == 5u || r == 6u || r == 7u; }
static bool    has_byte_reg(uint8_t r) { return r <= 3u; }

static const char *r16_name(uint8_t r) {
    static const char *const N[8] = { "%ax", "%cx", "%dx", "%bx", "%sp", "%bp", "%si", "%di" };
    return N[r & 7u];
}

static const char *r8l_name(uint8_t r) {
    static const char *const N[4] = { "%al", "%cl", "%dl", "%bl" };
    return N[r & 3u];
}

static const char *r8h_name(uint8_t r) {
    static const char *const N[4] = { "%ah", "%ch", "%dh", "%bh" };
    return N[r & 3u];
}

static uint8_t cc_code(MCond c) {
    switch (c) {
        case MCOND_VS: return 0x0u;
        case MCOND_VC: return 0x1u;
        case MCOND_CC: return 0x2u;
        case MCOND_CS: return 0x3u;
        case MCOND_EQ: return 0x4u;
        case MCOND_NE: return 0x5u;
        case MCOND_LS: return 0x6u;
        case MCOND_HI: return 0x7u;
        case MCOND_MI: return 0x8u;
        case MCOND_PL: return 0x9u;
        case MCOND_P:  return 0xAu;
        case MCOND_NP: return 0xBu;
        case MCOND_LT: return 0xCu;
        case MCOND_GE: return 0xDu;
        case MCOND_LE: return 0xEu;
        case MCOND_GT: return 0xFu;
    }
    return 0x4u;
}

static const char *cc_mnem(uint8_t cc) {
    static const char *const M[16] = {
        "jo", "jno", "jb", "jae", "je", "jne", "jbe", "ja",
        "js", "jns", "jp", "jnp", "jl", "jge", "jle", "jg"
    };
    return M[cc & 15u];
}

static uint32_t redir_blk(const I8086Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const I8086Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static void eb(I8086Ctx *c, uint8_t v) {
    if (c->obj) pir_obj_emit_u8(c->obj, c->cur_sec, v);
}

static void ew(I8086Ctx *c, uint16_t v) {
    if (c->obj) pir_obj_emit_u16_le(c->obj, c->cur_sec, v);
}

static uint32_t alloc_local(I8086Ctx *c) {
    uint32_t id = c->local_seq++;
    if (c->obj && id >= c->local_cap) {
        uint32_t nc = c->local_cap ? c->local_cap * 2u : 64u;
        while (nc <= id) nc *= 2u;
        c->local_off = (uint64_t *)realloc(c->local_off, (size_t)nc * sizeof(uint64_t));
        if (!c->local_off) abort();
        c->local_cap = nc;
    }
    return id;
}

static void add_fixup(I8086Ctx *c, I86FixKind kind, uint64_t pos, uint32_t target) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        c->fixups = (I86Fixup *)realloc(c->fixups, (size_t)nc * sizeof(I86Fixup));
        if (!c->fixups) abort();
        c->fix_cap = nc;
    }
    c->fixups[c->fix_len].kind   = kind;
    c->fixups[c->fix_len].pos    = pos;
    c->fixups[c->fix_len].target = target;
    c->fix_len++;
}

static void emit_local_lbl(I8086Ctx *c, uint32_t id) {
    if (c->out) fprintf(c->out, ".L86_%u_%u:\n", c->cur_fn_idx, id);
    else if (c->obj) c->local_off[id] = cur_pos(c);
}

static uint8_t modrm(uint8_t mod, uint8_t reg, uint8_t rm) {
    return (uint8_t)(((mod & 3u) << 6u) | ((reg & 7u) << 3u) | (rm & 7u));
}

/* 16-bit ModR/M rm field for valid address base {BX=3, BP=5, SI=6, DI=7}. */
static uint8_t addr_rm(uint8_t base) {
    switch (base) {
        case 3u: return 7u; /* [bx] */
        case 5u: return 6u; /* [bp+disp] */
        case 6u: return 4u; /* [si] */
        case 7u: return 5u; /* [di] */
        default: return 7u;
    }
}

static void emit_modrm_mem(I8086Ctx *c, uint8_t reg_field, uint8_t base, int16_t disp) {
    uint8_t rm = addr_rm(base);
    if (disp == 0 && base != 5u) {
        eb(c, modrm(0u, reg_field, rm));
    } else if (disp >= -128 && disp <= 127) {
        eb(c, modrm(1u, reg_field, rm));
        eb(c, (uint8_t)(int8_t)disp);
    } else {
        eb(c, modrm(2u, reg_field, rm));
        ew(c, (uint16_t)disp);
    }
}

static void fmt_mem(FILE *out, uint8_t base, int16_t disp) {
    if (disp == 0) fprintf(out, "(%s)", r16_name(base));
    else           fprintf(out, "%d(%s)", (int)disp, r16_name(base));
}

/* Pick an address reg from {BX=3, SI=6, DI=7} not equal to avoid0 or avoid1. */
static uint8_t pick_addr_reg(uint8_t avoid0, uint8_t avoid1) {
    static const uint8_t cands[3] = { 3u, 6u, 7u };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (cands[i] != avoid0 && cands[i] != avoid1) return cands[i];
    }
    return 3u;
}

/* =========================================================================
 * Low-Level 8086 Instruction Emitters (Unified ASM + Binary)
 * ========================================================================= */

static void x86_push(I8086Ctx *c, uint8_t r) {
    if (c->out) fprintf(c->out, "\tpushw %s\n", r16_name(r));
    else eb(c, (uint8_t)(0x50u + r));
}

static void x86_pop(I8086Ctx *c, uint8_t r) {
    if (c->out) fprintf(c->out, "\tpopw %s\n", r16_name(r));
    else eb(c, (uint8_t)(0x58u + r));
}

static void x86_pushf(I8086Ctx *c) {
    if (c->out) fprintf(c->out, "\tpushfw\n"); else eb(c, 0x9Cu);
}

static void x86_popf(I8086Ctx *c) {
    if (c->out) fprintf(c->out, "\tpopfw\n"); else eb(c, 0x9Du);
}

static void x86_cli(I8086Ctx *c) {
    if (c->out) fprintf(c->out, "\tcli\n"); else eb(c, 0xFAu);
}

static void x86_xchg_ax(I8086Ctx *c, uint8_t r) {
    if (r == 0u) return;
    if (c->out) fprintf(c->out, "\txchgw %%ax, %s\n", r16_name(r));
    else eb(c, (uint8_t)(0x90u + r));
}

static void x86_xchg_lh(I8086Ctx *c, uint8_t r) {
    /* xchgb rL, rH (r in 0..3) */
    if (c->out) fprintf(c->out, "\txchgb %s, %s\n", r8l_name(r), r8h_name(r));
    else { eb(c, 0x86u); eb(c, modrm(3u, r, (uint8_t)(r + 4u))); }
}

static void x86_mov_rr16(I8086Ctx *c, uint8_t dst, uint8_t src) {
    if (dst == src) return;
    if (c->out) fprintf(c->out, "\tmovw %s, %s\n", r16_name(src), r16_name(dst));
    else { eb(c, 0x89u); eb(c, modrm(3u, src, dst)); }
}

static void x86_mov_r8(I8086Ctx *c, uint8_t dst8, uint8_t src8) {
    const char *dn = (dst8 < 4u) ? r8l_name(dst8) : r8h_name(dst8 & 3u);
    const char *sn = (src8 < 4u) ? r8l_name(src8) : r8h_name(src8 & 3u);
    if (dst8 == src8) return;
    if (c->out) fprintf(c->out, "\tmovb %s, %s\n", sn, dn);
    else { eb(c, 0x88u); eb(c, modrm(3u, src8, dst8)); }
}

static void x86_mov_ri16(I8086Ctx *c, uint8_t dst, uint16_t imm, bool allow_xor) {
    if (imm == 0u && allow_xor) {
        if (c->out) fprintf(c->out, "\txorw %s, %s\n", r16_name(dst), r16_name(dst));
        else { eb(c, 0x31u); eb(c, modrm(3u, dst, dst)); }
        return;
    }
    if (c->out) fprintf(c->out, "\tmovw $0x%04x, %s\n", (unsigned)imm, r16_name(dst));
    else { eb(c, (uint8_t)(0xB8u + dst)); ew(c, imm); }
}

static void x86_mov_ri8(I8086Ctx *c, uint8_t dst8, uint8_t imm) {
    const char *dn = (dst8 < 4u) ? r8l_name(dst8) : r8h_name(dst8 & 3u);
    if (c->out) fprintf(c->out, "\tmovb $0x%02x, %s\n", (unsigned)imm, dn);
    else { eb(c, (uint8_t)(0xB0u + dst8)); eb(c, imm); }
}

static void x86_mov_sym(I8086Ctx *c, uint8_t dst, const char *name, int64_t off) {
    if (c->out) {
        fprintf(c->out, "\tmovw $");
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        if (off > 0) fprintf(c->out, "+%lld", (long long)off);
        else if (off < 0) fprintf(c->out, "%lld", (long long)off);
        fprintf(c->out, ", %s\n", r16_name(dst));
    } else {
        eb(c, (uint8_t)(0xB8u + dst));
        uint64_t pos = cur_pos(c);
        ew(c, 0u);
        uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_386_16, off);
    }
}

static void x86_lea(I8086Ctx *c, uint8_t dst, uint8_t base, int16_t disp) {
    if (disp == 0) { x86_mov_rr16(c, dst, base); return; }
    if (!is_addr_reg(base)) {
        if (is_addr_reg(dst)) {
            x86_mov_rr16(c, dst, base);
            x86_lea(c, dst, dst, disp);
        } else {
            uint8_t t = pick_addr_reg(dst, base);
            x86_push(c, t);
            x86_mov_rr16(c, t, base);
            int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
            x86_lea(c, dst, t, adj);
            x86_pop(c, t);
        }
        return;
    }
    if (c->out) {
        fprintf(c->out, "\tleaw ");
        fmt_mem(c->out, base, disp);
        fprintf(c->out, ", %s\n", r16_name(dst));
    } else {
        eb(c, 0x8Du);
        emit_modrm_mem(c, dst, base, disp);
    }
}

static void x86_cbw(I8086Ctx *c) {
    if (c->out) fprintf(c->out, "\tcbtw\n"); else eb(c, 0x98u);
}

static void x86_cwd(I8086Ctx *c) {
    if (c->out) fprintf(c->out, "\tcwtd\n"); else eb(c, 0x99u);
}

static void x86_inc16(I8086Ctx *c, uint8_t r) {
    if (c->out) fprintf(c->out, "\tincw %s\n", r16_name(r));
    else eb(c, (uint8_t)(0x40u + r));
}

static void x86_dec16(I8086Ctx *c, uint8_t r) {
    if (c->out) fprintf(c->out, "\tdecw %s\n", r16_name(r));
    else eb(c, (uint8_t)(0x48u + r));
}

static void x86_alu_rr(I8086Ctx *c, uint8_t op16, const char *mnem, uint8_t dst, uint8_t src, uint8_t w) {
    if (w == 1u) {
        if (c->out) fprintf(c->out, "\t%sb %s, %s\n", mnem, r8l_name(src), r8l_name(dst));
        else { eb(c, (uint8_t)(op16 - 1u)); eb(c, modrm(3u, src, dst)); }
    } else {
        if (c->out) fprintf(c->out, "\t%sw %s, %s\n", mnem, r16_name(src), r16_name(dst));
        else { eb(c, op16); eb(c, modrm(3u, src, dst)); }
    }
}

static void x86_alu_ri16(I8086Ctx *c, uint8_t ext, const char *mnem, uint8_t dst, int16_t imm) {
    if (ext == 0u && imm == 1)  { x86_inc16(c, dst); return; }
    if (ext == 0u && imm == -1) { x86_dec16(c, dst); return; }
    if (ext == 5u && imm == 1)  { x86_dec16(c, dst); return; }
    if (ext == 5u && imm == -1) { x86_inc16(c, dst); return; }
    if (c->out) {
        fprintf(c->out, "\t%sw $%d, %s\n", mnem, (int)imm, r16_name(dst));
    } else if (imm >= -128 && imm <= 127) {
        eb(c, 0x83u);
        eb(c, modrm(3u, ext, dst));
        eb(c, (uint8_t)(int8_t)imm);
    } else if (dst == 0u) {
        eb(c, (uint8_t)(((uint32_t)ext << 3u) | 0x05u));
        ew(c, (uint16_t)imm);
    } else {
        eb(c, 0x81u);
        eb(c, modrm(3u, ext, dst));
        ew(c, (uint16_t)imm);
    }
}

static void x86_load_mem(I8086Ctx *c, uint8_t dst, uint8_t base, int16_t disp, uint8_t w) {
    if (!is_addr_reg(base)) {
        if (is_addr_reg(dst) && (w == 2u || has_byte_reg(dst))) {
            x86_mov_rr16(c, dst, base);
            x86_load_mem(c, dst, dst, disp, w);
        } else {
            uint8_t t = pick_addr_reg(dst, (w == 1u && !has_byte_reg(dst)) ? 0u : 8u);
            x86_push(c, t);
            x86_mov_rr16(c, t, base);
            int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
            x86_load_mem(c, dst, t, adj, w);
            x86_pop(c, t);
        }
        return;
    }
    if (w == 1u) {
        if (!has_byte_reg(dst)) {
            /* dst is SI or DI -> temporarily swap with AX. If base == dst, copy base first! */
            if (base == dst) {
                uint8_t t = pick_addr_reg(dst, 8u);
                x86_push(c, t);
                x86_mov_rr16(c, t, base);
                x86_xchg_ax(c, dst);
                if (c->out) { fprintf(c->out, "\tmovb "); fmt_mem(c->out, t, disp); fprintf(c->out, ", %%al\n"); }
                else { eb(c, 0x8Au); emit_modrm_mem(c, 0u, t, disp); }
                x86_xchg_ax(c, dst);
                x86_pop(c, t);
            } else {
                x86_xchg_ax(c, dst);
                if (c->out) { fprintf(c->out, "\tmovb "); fmt_mem(c->out, base, disp); fprintf(c->out, ", %%al\n"); }
                else { eb(c, 0x8Au); emit_modrm_mem(c, 0u, base, disp); }
                x86_xchg_ax(c, dst);
            }
        } else {
            if (c->out) { fprintf(c->out, "\tmovb "); fmt_mem(c->out, base, disp); fprintf(c->out, ", %s\n", r8l_name(dst)); }
            else { eb(c, 0x8Au); emit_modrm_mem(c, dst, base, disp); }
        }
    } else {
        if (c->out) { fprintf(c->out, "\tmovw "); fmt_mem(c->out, base, disp); fprintf(c->out, ", %s\n", r16_name(dst)); }
        else { eb(c, 0x8Bu); emit_modrm_mem(c, dst, base, disp); }
    }
}

static void x86_store_mem(I8086Ctx *c, uint8_t src, uint8_t base, int16_t disp, uint8_t w) {
    if (!is_addr_reg(base)) {
        uint8_t t = pick_addr_reg(src, (w == 1u && !has_byte_reg(src)) ? 0u : 8u);
        x86_push(c, t);
        x86_mov_rr16(c, t, base);
        int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
        x86_store_mem(c, src, t, adj, w);
        x86_pop(c, t);
        return;
    }
    if (w == 1u) {
        if (!has_byte_reg(src)) {
            if (base == src) {
                uint8_t t = pick_addr_reg(src, 8u);
                x86_push(c, t);
                x86_mov_rr16(c, t, base);
                x86_xchg_ax(c, src);
                if (c->out) { fprintf(c->out, "\tmovb %%al, "); fmt_mem(c->out, t, disp); fprintf(c->out, "\n"); }
                else { eb(c, 0x88u); emit_modrm_mem(c, 0u, t, disp); }
                x86_xchg_ax(c, src);
                x86_pop(c, t);
            } else {
                x86_xchg_ax(c, src);
                if (c->out) { fprintf(c->out, "\tmovb %%al, "); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
                else { eb(c, 0x88u); emit_modrm_mem(c, 0u, base, disp); }
                x86_xchg_ax(c, src);
            }
        } else {
            if (c->out) { fprintf(c->out, "\tmovb %s, ", r8l_name(src)); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
            else { eb(c, 0x88u); emit_modrm_mem(c, src, base, disp); }
        }
    } else {
        if (c->out) { fprintf(c->out, "\tmovw %s, ", r16_name(src)); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
        else { eb(c, 0x89u); emit_modrm_mem(c, src, base, disp); }
    }
}

static void x86_store_imm_mem(I8086Ctx *c, uint8_t base, int16_t disp, uint16_t imm, uint8_t w) {
    if (!is_addr_reg(base)) {
        uint8_t t = pick_addr_reg(base, 8u);
        x86_push(c, t);
        x86_mov_rr16(c, t, base);
        int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
        x86_store_imm_mem(c, t, adj, imm, w);
        x86_pop(c, t);
        return;
    }
    if (w == 1u) {
        if (c->out) { fprintf(c->out, "\tmovb $0x%02x, ", (unsigned)(imm & 0xFFu)); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
        else { eb(c, 0xC6u); emit_modrm_mem(c, 0u, base, disp); eb(c, (uint8_t)(imm & 0xFFu)); }
    } else {
        if (c->out) { fprintf(c->out, "\tmovw $0x%04x, ", (unsigned)imm); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
        else { eb(c, 0xC7u); emit_modrm_mem(c, 0u, base, disp); ew(c, imm); }
    }
}

static void x86_alu_rm(I8086Ctx *c, uint8_t op_rm, const char *mnem, uint8_t reg, uint8_t base, int16_t disp, bool mem_lhs) {
    if (!is_addr_reg(base)) {
        uint8_t t = pick_addr_reg(reg, base);
        x86_push(c, t);
        x86_mov_rr16(c, t, base);
        int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
        x86_alu_rm(c, op_rm, mnem, reg, t, adj, mem_lhs);
        x86_pop(c, t);
        return;
    }
    if (c->out) {
        if (mem_lhs) {
            fprintf(c->out, "\t%sw %s, ", mnem, r16_name(reg)); fmt_mem(c->out, base, disp); fprintf(c->out, "\n");
        } else {
            fprintf(c->out, "\t%sw ", mnem); fmt_mem(c->out, base, disp); fprintf(c->out, ", %s\n", r16_name(reg));
        }
    } else {
        eb(c, op_rm);
        emit_modrm_mem(c, reg, base, disp);
    }
}

static void x86_alu_mi(I8086Ctx *c, uint8_t ext, const char *mnem, uint8_t base, int16_t disp, int16_t imm) {
    if (!is_addr_reg(base)) {
        uint8_t t = pick_addr_reg(base, 8u);
        x86_push(c, t);
        x86_mov_rr16(c, t, base);
        int16_t adj = (base == 4u) ? (int16_t)(disp + 2) : disp;
        x86_alu_mi(c, ext, mnem, t, adj, imm);
        x86_pop(c, t);
        return;
    }
    if ((ext == 0u && imm == 1) || (ext == 5u && imm == -1)) {
        if (c->out) { fprintf(c->out, "\tincw "); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
        else { eb(c, 0xFFu); emit_modrm_mem(c, 0u, base, disp); }
        return;
    }
    if ((ext == 5u && imm == 1) || (ext == 0u && imm == -1)) {
        if (c->out) { fprintf(c->out, "\tdecw "); fmt_mem(c->out, base, disp); fprintf(c->out, "\n"); }
        else { eb(c, 0xFFu); emit_modrm_mem(c, 1u, base, disp); }
        return;
    }
    if (c->out) {
        fprintf(c->out, "\t%sw $%d, ", mnem, (int)imm); fmt_mem(c->out, base, disp); fprintf(c->out, "\n");
    } else if (imm >= -128 && imm <= 127) {
        eb(c, 0x83u); emit_modrm_mem(c, ext, base, disp); eb(c, (uint8_t)(int8_t)imm);
    } else {
        eb(c, 0x81u); emit_modrm_mem(c, ext, base, disp); ew(c, (uint16_t)imm);
    }
}

static void x86_jcc_local(I8086Ctx *c, uint8_t cc, uint32_t lid) {
    if (c->out) {
        fprintf(c->out, "\t%s .L86_%u_%u\n", cc_mnem(cc), c->cur_fn_idx, lid);
    } else {
        eb(c, (uint8_t)(0x70u + cc));
        add_fixup(c, I86_FIX_REL8_LOCAL, cur_pos(c), lid);
        eb(c, 0u);
    }
}

static void x86_jmp_blk(I8086Ctx *c, uint32_t blk_id) {
    uint32_t t = redir_blk(c, blk_id);
    if (c->out) {
        fprintf(c->out, "\tjmp .LBB%u_%u\n", c->cur_fn_idx, t);
    } else if (!c->force_long_br) {
        eb(c, 0xEBu);
        add_fixup(c, I86_FIX_REL8_BLK, cur_pos(c), t);
        eb(c, 0u);
    } else {
        eb(c, 0xE9u);
        add_fixup(c, I86_FIX_REL16_BLK, cur_pos(c), t);
        ew(c, 0u);
    }
}

static void x86_jcc_blk(I8086Ctx *c, uint8_t cc, uint32_t blk_id) {
    uint32_t t = redir_blk(c, blk_id);
    if (c->out) {
        /* Always emit strict 8086 inverted-jcc + near jmp in text asm so clang never emits 386 0F 8x! */
        uint32_t skip = alloc_local(c);
        fprintf(c->out, "\t%s .L86_%u_%u\n", cc_mnem(cc ^ 1u), c->cur_fn_idx, skip);
        fprintf(c->out, "\tjmp .LBB%u_%u\n", c->cur_fn_idx, t);
        emit_local_lbl(c, skip);
    } else if (!c->force_long_br) {
        eb(c, (uint8_t)(0x70u + cc));
        add_fixup(c, I86_FIX_REL8_BLK, cur_pos(c), t);
        eb(c, 0u);
    } else {
        /* Strict 8086 long conditional branch: j!cc +3; jmp rel16 (5 bytes, ZERO 386 opcodes!) */
        eb(c, (uint8_t)(0x70u + (cc ^ 1u)));
        eb(c, 3u);
        eb(c, 0xE9u);
        add_fixup(c, I86_FIX_REL16_BLK, cur_pos(c), t);
        ew(c, 0u);
    }
}

static void x86_call_sym(I8086Ctx *c, const char *name) {
    if (c->out) {
        fprintf(c->out, "\tcall ");
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        fprintf(c->out, "\n");
    } else {
        eb(c, 0xE8u);
        uint64_t pos = cur_pos(c);
        ew(c, 0u);
        uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_386_PC16, -2);
    }
}

static void x86_shift1(I8086Ctx *c, uint8_t ext, const char *mnem, uint8_t r, uint8_t w) {
    if (w == 1u) {
        if (c->out) fprintf(c->out, "\t%sb $1, %s\n", mnem, r8l_name(r));
        else { eb(c, 0xD0u); eb(c, modrm(3u, ext, r)); }
    } else if (ext == 4u) {
        /* SHL r16, 1 == ADD r16, r16 (faster on 8086: 2 bytes, 3 cycles!) */
        x86_alu_rr(c, 0x01u, "add", r, r, 2u);
    } else {
        if (c->out) fprintf(c->out, "\t%sw $1, %s\n", mnem, r16_name(r));
        else { eb(c, 0xD1u); eb(c, modrm(3u, ext, r)); }
    }
}

static void x86_shift_cl(I8086Ctx *c, uint8_t ext, const char *mnem, uint8_t r, uint8_t w) {
    if (w == 1u) {
        if (c->out) fprintf(c->out, "\t%sb %%cl, %s\n", mnem, r8l_name(r));
        else { eb(c, 0xD2u); eb(c, modrm(3u, ext, r)); }
    } else {
        if (c->out) fprintf(c->out, "\t%sw %%cl, %s\n", mnem, r16_name(r));
        else { eb(c, 0xD3u); eb(c, modrm(3u, ext, r)); }
    }
}

static void emit_atomic_rmw(I8086Ctx *c, const MInst *ins) {
    /* Pinned by i8086_isel: dst_old = AX(0), ptr = BX(3), val = DX(2) */
    uint8_t w = ins->width;
    x86_pushf(c);
    x86_cli(c);
    x86_load_mem(c, 0u, 3u, 0, w); /* AX/AL = old */
    if ((PirRmwOp)ins->aux_id == PIR_RMW_XCHG) {
        x86_store_mem(c, 2u, 3u, 0, w);
        x86_popf(c);
        return;
    }
    /* Compute new value in CX (save/restore CX across atomic op). */
    x86_push(c, 1u);
    x86_mov_rr16(c, 1u, 0u); /* CX = old */
    switch ((PirRmwOp)ins->aux_id) {
        case PIR_RMW_ADD:  x86_alu_rr(c, 0x01u, "add", 1u, 2u, w); break;
        case PIR_RMW_SUB:  x86_alu_rr(c, 0x29u, "sub", 1u, 2u, w); break;
        case PIR_RMW_AND:  x86_alu_rr(c, 0x21u, "and", 1u, 2u, w); break;
        case PIR_RMW_OR:   x86_alu_rr(c, 0x09u, "or",  1u, 2u, w); break;
        case PIR_RMW_XOR:  x86_alu_rr(c, 0x31u, "xor", 1u, 2u, w); break;
        case PIR_RMW_NAND:
            x86_alu_rr(c, 0x21u, "and", 1u, 2u, w);
            if (w == 1u) {
                if (c->out) fprintf(c->out, "\tnotb %%cl\n");
                else { eb(c, 0xF6u); eb(c, modrm(3u, 2u, 1u)); }
            } else {
                if (c->out) fprintf(c->out, "\tnotw %%cx\n");
                else { eb(c, 0xF7u); eb(c, modrm(3u, 2u, 1u)); }
            }
            break;
        case PIR_RMW_MIN_S: case PIR_RMW_MAX_S:
        case PIR_RMW_MIN_U: case PIR_RMW_MAX_U: {
            uint32_t l_keep = alloc_local(c);
            uint8_t cc = (ins->aux_id == PIR_RMW_MIN_S) ? 0xEu /* jle */
                       : (ins->aux_id == PIR_RMW_MAX_S) ? 0xDu /* jge */
                       : (ins->aux_id == PIR_RMW_MIN_U) ? 0x6u /* jbe */ : 0x3u /* jae */;
            x86_alu_rr(c, 0x39u, "cmp", 1u, 2u, w);
            x86_jcc_local(c, cc, l_keep);
            x86_mov_rr16(c, 1u, 2u);
            emit_local_lbl(c, l_keep);
            break;
        }
        case PIR_RMW_XCHG:
            break;
    }
    x86_store_mem(c, 1u, 3u, 0, w);
    x86_pop(c, 1u);
    x86_popf(c);
}

static void emit_mir_inst(I8086Ctx *c, const MFunc *mf, const MInst *ins,
                          bool invert_br, uint32_t inv_tgt) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_X64_MOV_RR:
            x86_mov_rr16(c, reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg));
            return;

        case MI_X64_MOV_RI:
            x86_mov_ri16(c, reg16(ins->ops[0].u.preg), (uint16_t)ins->ops[1].u.imm, ins->aux_id != 0u);
            return;

        case MI_X64_SYM_ADDR:
            x86_mov_sym(c, reg16(ins->ops[0].u.preg), ins->ops[1].u.sym.name, ins->ops[1].u.sym.offset);
            return;

        case MI_X64_LEA:
            x86_lea(c, reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), (int16_t)ins->ops[2].u.imm);
            return;

        case MI_X64_MOV_RM:
            x86_load_mem(c, reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg),
                         (int16_t)ins->ops[2].u.imm, ins->width);
            return;

        case MI_X64_MOV_MR:
            x86_store_mem(c, reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg),
                          (int16_t)ins->ops[2].u.imm, ins->width);
            return;

        case MI_X64_MOV_MI:
            x86_store_imm_mem(c, reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm,
                              (uint16_t)ins->ops[2].u.imm, ins->width);
            return;

        case MI_X64_MOV_RSP:
            if (ins->aux_id == 0u) x86_mov_rr16(c, reg16(ins->ops[0].u.preg), 4u);
            else                   x86_mov_rr16(c, 4u, reg16(ins->ops[0].u.preg));
            return;

        case MI_X64_PUSH:
            x86_push(c, reg16(ins->ops[0].u.preg));
            return;

        case MI_X64_POP:
            x86_pop(c, reg16(ins->ops[0].u.preg));
            return;

        case MI_X64_MOVZX: {
            uint8_t d = reg16(ins->ops[0].u.preg);
            uint8_t s = reg16(ins->ops[1].u.preg);
            x86_mov_rr16(c, d, s);
            if (has_byte_reg(d)) {
                x86_mov_ri8(c, (uint8_t)(d + 4u), 0u);
            } else {
                x86_alu_ri16(c, 4u, "and", d, 0x00FF);
            }
            return;
        }

        case MI_X64_MOVSX: {
            uint8_t d = reg16(ins->ops[0].u.preg);
            uint8_t s = reg16(ins->ops[1].u.preg);
            if (d == 0u) {
                x86_mov_rr16(c, 0u, s);
                x86_cbw(c);
            } else {
                x86_mov_rr16(c, d, s);
                x86_xchg_ax(c, d);
                x86_cbw(c);
                x86_xchg_ax(c, d);
            }
            return;
        }

        case MI_X64_ADD_RR: x86_alu_rr(c, 0x01u, "add", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_OR_RR:  x86_alu_rr(c, 0x09u, "or",  reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_ADC_RR: x86_alu_rr(c, 0x11u, "adc", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_SBB_RR: x86_alu_rr(c, 0x19u, "sbb", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_AND_RR: x86_alu_rr(c, 0x21u, "and", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_SUB_RR: x86_alu_rr(c, 0x29u, "sub", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_XOR_RR: x86_alu_rr(c, 0x31u, "xor", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;
        case MI_X64_CMP_RR: x86_alu_rr(c, 0x39u, "cmp", reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg), ins->width); return;

        case MI_X64_ADD_RI: x86_alu_ri16(c, 0u, "add", reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;
        case MI_X64_OR_RI:  x86_alu_ri16(c, 1u, "or",  reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;
        case MI_X64_AND_RI: x86_alu_ri16(c, 4u, "and", reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;
        case MI_X64_SUB_RI: x86_alu_ri16(c, 5u, "sub", reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;
        case MI_X64_XOR_RI: x86_alu_ri16(c, 6u, "xor", reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;
        case MI_X64_CMP_RI: x86_alu_ri16(c, 7u, "cmp", reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm); return;

        case MI_X64_ALU_RM: {
            uint8_t op_rm = 0x03u;
            const char *m = "add";
            switch (ins->aux_id) {
                case MI_X64_ADD_RR: op_rm = 0x03u; m = "add"; break;
                case MI_X64_OR_RR:  op_rm = 0x0Bu; m = "or";  break;
                case MI_X64_AND_RR: op_rm = 0x23u; m = "and"; break;
                case MI_X64_SUB_RR: op_rm = 0x2Bu; m = "sub"; break;
                case MI_X64_XOR_RR: op_rm = 0x33u; m = "xor"; break;
                default: break;
            }
            x86_alu_rm(c, op_rm, m, reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg),
                       (int16_t)ins->ops[2].u.imm, false);
            return;
        }

        case MI_X64_CMP_RM:
            x86_alu_rm(c, ins->aux_id ? 0x39u : 0x3Bu, "cmp",
                       reg16(ins->ops[0].u.preg), reg16(ins->ops[1].u.preg),
                       (int16_t)ins->ops[2].u.imm, ins->aux_id != 0u);
            return;

        case MI_X64_ALU_MI: {
            uint8_t ext = 0u;
            const char *m = "add";
            switch (ins->aux_id) {
                case MI_X64_ADD_RI: ext = 0u; m = "add"; break;
                case MI_X64_OR_RI:  ext = 1u; m = "or";  break;
                case MI_X64_AND_RI: ext = 4u; m = "and"; break;
                case MI_X64_SUB_RI: ext = 5u; m = "sub"; break;
                case MI_X64_XOR_RI: ext = 6u; m = "xor"; break;
                default: break;
            }
            x86_alu_mi(c, ext, m, reg16(ins->ops[0].u.preg), (int16_t)ins->ops[1].u.imm,
                       (int16_t)ins->ops[2].u.imm);
            return;
        }

        case MI_X64_TEST_RR: {
            uint8_t r0 = reg16(ins->ops[0].u.preg), r1 = reg16(ins->ops[1].u.preg);
            if (c->out) fprintf(c->out, "\ttestw %s, %s\n", r16_name(r1), r16_name(r0));
            else { eb(c, 0x85u); eb(c, modrm(3u, r1, r0)); }
            return;
        }

        case MI_X64_TEST_RI: {
            uint8_t r0 = reg16(ins->ops[0].u.preg);
            uint16_t imm = (uint16_t)ins->ops[1].u.imm;
            if (c->out) {
                fprintf(c->out, "\ttestw $0x%04x, %s\n", (unsigned)imm, r16_name(r0));
            } else if (r0 == 0u) {
                eb(c, 0xA9u); ew(c, imm);
            } else {
                eb(c, 0xF7u); eb(c, modrm(3u, 0u, r0)); ew(c, imm);
            }
            return;
        }

        case MI_X64_NOT: {
            uint8_t r = reg16(ins->ops[0].u.preg);
            if (c->out) fprintf(c->out, "\tnotw %s\n", r16_name(r));
            else { eb(c, 0xF7u); eb(c, modrm(3u, 2u, r)); }
            return;
        }

        case MI_X64_NEG: {
            uint8_t r = reg16(ins->ops[0].u.preg);
            if (c->out) fprintf(c->out, "\tnegw %s\n", r16_name(r));
            else { eb(c, 0xF7u); eb(c, modrm(3u, 3u, r)); }
            return;
        }

        case MI_X64_MUL_1:
        case MI_X64_IMUL_1: {
            uint8_t r = reg16(ins->ops[2].u.preg);
            bool is_s = (ins->op == MI_X64_IMUL_1);
            if (c->out) fprintf(c->out, "\t%sw %s\n", is_s ? "imul" : "mul", r16_name(r));
            else { eb(c, 0xF7u); eb(c, modrm(3u, is_s ? 5u : 4u, r)); }
            return;
        }

        case MI_X64_CQO:
            x86_cwd(c);
            return;

        case MI_X64_DIV:
        case MI_X64_IDIV: {
            uint8_t r = reg16(ins->ops[2].u.preg);
            bool is_s = (ins->op == MI_X64_IDIV);
            if (c->out) fprintf(c->out, "\t%sw %s\n", is_s ? "idiv" : "div", r16_name(r));
            else { eb(c, 0xF7u); eb(c, modrm(3u, is_s ? 7u : 6u, r)); }
            return;
        }

        case MI_X64_SHL_RI:
        case MI_X64_SHR_RI:
        case MI_X64_SAR_RI:
        case MI_X64_ROL_RI:
        case MI_X64_ROR_RI: {
            uint8_t r = reg16(ins->ops[0].u.preg);
            uint32_t k = (uint32_t)ins->ops[1].u.imm & (ins->width == 1u ? 7u : 15u);
            if (k == 0u) return;
            /* Fast byte-swap / byte-shift idioms for k == 8 on 16-bit registers! */
            if (ins->width == 2u && k == 8u) {
                if ((ins->op == MI_X64_ROL_RI || ins->op == MI_X64_ROR_RI) && has_byte_reg(r)) {
                    x86_xchg_lh(c, r);
                    return;
                }
                if (ins->op == MI_X64_SHL_RI && has_byte_reg(r)) {
                    x86_mov_r8(c, (uint8_t)(r + 4u), r);
                    x86_mov_ri8(c, r, 0u);
                    return;
                }
                if (ins->op == MI_X64_SHR_RI && has_byte_reg(r)) {
                    x86_mov_r8(c, r, (uint8_t)(r + 4u));
                    x86_mov_ri8(c, (uint8_t)(r + 4u), 0u);
                    return;
                }
                if (ins->op == MI_X64_SAR_RI) {
                    if (r == 0u) {
                        x86_mov_r8(c, 0u, 4u);
                        x86_cbw(c);
                    } else {
                        x86_xchg_ax(c, r);
                        x86_mov_r8(c, 0u, 4u);
                        x86_cbw(c);
                        x86_xchg_ax(c, r);
                    }
                    return;
                }
                /* SI/DI shift/rotate by 8: use CL safely preserving CX */
                x86_push(c, 1u);
                x86_mov_ri8(c, 1u, 8u);
                uint8_t ext = (uint8_t)((ins->op == MI_X64_SHL_RI) ? 4u : (ins->op == MI_X64_SHR_RI) ? 5u
                            : (ins->op == MI_X64_SAR_RI) ? 7u : (ins->op == MI_X64_ROL_RI) ? 0u : 1u);
                const char *mn = (ins->op == MI_X64_SHL_RI) ? "shl" : (ins->op == MI_X64_SHR_RI) ? "shr"
                               : (ins->op == MI_X64_SAR_RI) ? "sar" : (ins->op == MI_X64_ROL_RI) ? "rol" : "ror";
                x86_shift_cl(c, ext, mn, r, 2u);
                x86_pop(c, 1u);
                return;
            }
            uint8_t ext = (uint8_t)((ins->op == MI_X64_SHL_RI) ? 4u : (ins->op == MI_X64_SHR_RI) ? 5u
                        : (ins->op == MI_X64_SAR_RI) ? 7u : (ins->op == MI_X64_ROL_RI) ? 0u : 1u);
            const char *mn = (ins->op == MI_X64_SHL_RI) ? "shl" : (ins->op == MI_X64_SHR_RI) ? "shr"
                           : (ins->op == MI_X64_SAR_RI) ? "sar" : (ins->op == MI_X64_ROL_RI) ? "rol" : "ror";
            for (uint32_t i = 0u; i < k; ++i) x86_shift1(c, ext, mn, r, ins->width);
            return;
        }

        case MI_X64_SHL_CL: x86_shift_cl(c, 4u, "shl", reg16(ins->ops[0].u.preg), ins->width); return;
        case MI_X64_SHR_CL: x86_shift_cl(c, 5u, "shr", reg16(ins->ops[0].u.preg), ins->width); return;
        case MI_X64_SAR_CL: x86_shift_cl(c, 7u, "sar", reg16(ins->ops[0].u.preg), ins->width); return;
        case MI_X64_ROL_CL: x86_shift_cl(c, 0u, "rol", reg16(ins->ops[0].u.preg), ins->width); return;
        case MI_X64_ROR_CL: x86_shift_cl(c, 1u, "ror", reg16(ins->ops[0].u.preg), ins->width); return;

        case MI_X64_SETCC: {
            uint8_t d  = reg16(ins->ops[0].u.preg);
            MCond   mc = ins->ops[1].u.cond;
            /* Branchless 8086 carry idiom for MCOND_CC (CF==1 -> 1, CF==0 -> 0): sbb d,d; neg d */
            if (mc == MCOND_CC) {
                x86_alu_rr(c, 0x19u, "sbb", d, d, 2u);
                if (c->out) fprintf(c->out, "\tnegw %s\n", r16_name(d));
                else { eb(c, 0xF7u); eb(c, modrm(3u, 3u, d)); }
                return;
            }
            uint32_t l_done = alloc_local(c);
            x86_mov_ri16(c, d, 1u, false); /* preserves flags! */
            x86_jcc_local(c, cc_code(mc), l_done);
            x86_mov_ri16(c, d, 0u, true);
            emit_local_lbl(c, l_done);
            return;
        }

        case MI_X64_ATOMIC_RMW:
            emit_atomic_rmw(c, ins);
            return;

        case MI_X64_ATOMIC_CAS: {
            /* Pinned by i8086_isel: exp/old=AX(0), ok=DX(2), ptr=BX(3), des=CX(1) */
            uint8_t w = ins->width;
            uint32_t l_ne = alloc_local(c);
            x86_pushf(c);
            x86_cli(c);
            x86_mov_ri16(c, 2u, 0u, true); /* ok = 0 */
            /* Compare [bx] with AX/AL: load old into SI (save SI!), compare, store CX/CL if equal */
            x86_push(c, 6u);
            x86_load_mem(c, 6u, 3u, 0, w); /* SI = old */
            x86_xchg_ax(c, 6u);            /* AX = old, SI = exp */
            if (w == 1u) {
                /* Compare AL (old) with low byte of SI (exp): swap back or cmp via DX */
                x86_mov_rr16(c, 2u, 6u);   /* DL = exp */
                x86_alu_rr(c, 0x39u, "cmp", 0u, 2u, 1u);
                x86_mov_ri16(c, 2u, 0u, false); /* preserves ZF! */
            } else {
                x86_alu_rr(c, 0x39u, "cmp", 0u, 6u, 2u);
            }
            x86_jcc_local(c, 0x5u /* jne */, l_ne);
            x86_store_mem(c, 1u, 3u, 0, w);
            x86_mov_ri16(c, 2u, 1u, false);
            emit_local_lbl(c, l_ne);
            x86_pop(c, 6u);
            x86_popf(c);
            return;
        }

        case MI_X64_JMP:
            x86_jmp_blk(c, ins->ops[0].u.block_id);
            return;

        case MI_X64_JCC: {
            MCond mc = invert_br ? pir_asm_invert_cond(ins->ops[0].u.cond) : ins->ops[0].u.cond;
            uint32_t tgt = invert_br ? inv_tgt : ins->ops[1].u.block_id;
            x86_jcc_blk(c, cc_code(mc), tgt);
            return;
        }

        case MI_X64_CALL:
            x86_call_sym(c, ins->ops[0].u.sym.name);
            return;

        case MI_X64_CALL_IND: {
            uint8_t r = reg16(ins->ops[0].u.preg);
            if (c->out) fprintf(c->out, "\tcallw *%s\n", r16_name(r));
            else { eb(c, 0xFFu); eb(c, modrm(3u, 2u, r)); }
            return;
        }

        case MI_X64_SWITCH_TBL: {
            /* Pinned index in BX(3): add bx, bx; jmpw *LJT(%bx) */
            uint32_t jtid = ins->ops[1].u.jtable_id;
            if (jtid >= mf->jtables.len) return;
            x86_alu_rr(c, 0x01u, "add", 3u, 3u, 2u);
            if (c->out) {
                fprintf(c->out, "\tjmpw *.LJT%u_%u(%%bx)\n", c->cur_fn_idx, jtid);
            } else {
                /* jmp word ptr [bx + disp16]: FF A7 disp16 */
                eb(c, 0xFFu);
                eb(c, 0xA7u);
                uint64_t pos = cur_pos(c);
                ew(c, 0u);
                pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, c->jt_syms[jtid], R_386_16, 0);
            }
            return;
        }

        case MI_X64_RET:
            if (c->out) fprintf(c->out, "\tretw\n"); else eb(c, 0xC3u);
            return;

        case MI_X64_UD2:
            /* Call runtime trap helper (exits emulator cleanly with code 132). */
            x86_call_sym(c, "__pir_mcu16_trap");
            return;

        default:
            pir_asm_unexpected_op("i8086", ins->op);
            c->encode_err = true;
            return;
    }
}

/* =========================================================================
 * Block Tail Planning & CodeEmitter Vtable
 * ========================================================================= */

static void emit_block(I8086Ctx *c, const MFunc *mf, uint32_t b, uint32_t next_b, uint32_t nb) {
    const MBlock *blk = &mf->blocks.data[b];
    uint32_t n = blk->insts.len;
    uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
    for (uint32_t j = n; j-- > 0u; ) {
        if (blk->insts.data[j].op == MI_NOP) continue;
        if (last_idx == UINT32_MAX) last_idx = j;
        else { prev_idx = j; break; }
    }
    bool skip_last = false, invert_br = false;
    uint32_t inv_tgt = 0u;
    if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_X64_JMP) {
        uint32_t jtgt = redir_blk(c, blk->insts.data[last_idx].ops[0].u.block_id);
        if (next_b < nb && jtgt == redir_blk(c, next_b)) {
            skip_last = true;
        } else if (prev_idx != UINT32_MAX && blk->insts.data[prev_idx].op == MI_X64_JCC) {
            uint32_t btgt = redir_blk(c, blk->insts.data[prev_idx].ops[1].u.block_id);
            if (next_b < nb && btgt == redir_blk(c, next_b)) {
                skip_last = true;
                invert_br = true;
                inv_tgt   = jtgt;
            }
        }
    }
    for (uint32_t j = 0u; j < n && !c->encode_err; ++j) {
        if (skip_last && j == last_idx) continue;
        bool inv = (invert_br && j == prev_idx);
        emit_mir_inst(c, mf, &blk->insts.data[j], inv, inv_tgt);
    }
}

static bool i8086_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    I8086Ctx *c = (I8086Ctx *)em->ctx;
    (void)target;
    if (c->out) {
        fprintf(c->out, "\t# Generated by pirc for Intel 8086 Real Mode (i8086-unknown-elf)\n");
        fprintf(c->out, "\t.code16\n");
        pir_asm_emit_dwarf_files(c->out, mod);
    }
    return true;
}

static bool i8086_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    I8086Ctx *c = (I8086Ctx *)em->ctx;
    c->cur_fn_idx    = mf->fn_index;
    c->local_seq     = 0u;
    c->fix_len       = 0u;
    c->force_long_br = false;
    c->encode_err    = false;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    c->blk_redir = blk_redir;

    uint32_t nb = mf->blocks.len;
    if (c->out) {
        pir_asm_emit_func_prologue(c->out, mod, c->target, mf, 0u, "@", NULL);
        for (uint32_t b = 0u; b < nb; ++b) {
            if (blk_skip[b]) continue;
            if (b > 0u) fprintf(c->out, ".LBB%u_%u:\n", mf->fn_index, b);
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_skip[next_b]) next_b++;
            emit_block(c, mf, b, next_b, nb);
        }
        pir_asm_emit_func_epilogue(c->out, mod, c->target, mf, NULL);
        if (mf->jtables.len > 0u) {
            fprintf(c->out, "\t.section .rodata\n\t.balign 2\n");
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                const MJTable *jt = &mf->jtables.data[j];
                fprintf(c->out, ".LJT%u_%u:\n", mf->fn_index, j);
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    fprintf(c->out, "\t.word .LBB%u_%u\n", mf->fn_index, redir_blk(c, jt->targets[e]));
                }
            }
            fprintf(c->out, "\t.text\n");
        }
    } else {
        const PirFunction *fn = mf->pir_fn;
        uint32_t sec;
        if (fn->section && fn->section[0]) {
            sec = pir_obj_get_custom_section(c->obj, fn->section, true, false, false, false);
        } else {
            /* Emit each function in its own .text.<name> section for pirld --gc-sections. */
            size_t nlen = strlen(fn->name);
            char *sec_name = (char *)malloc(nlen + 8u);
            if (!sec_name) abort();
            memcpy(sec_name, ".text.", 6u);
            memcpy(sec_name + 6u, fn->name, nlen + 1u);
            sec = pir_obj_get_custom_section(c->obj, sec_name, true, false, false, false);
            free(sec_name);
        }
        if (c->obj->secs[sec].len == 0u) c->obj->secs[sec].align = 2u;
        c->cur_sec = sec;
        uint64_t fn_start = cur_pos(c);
        PirObjSymBind bind = (fn->linkage == PIR_LINK_INTERNAL) ? PIR_SYM_LOCAL
                           : (fn->linkage == PIR_LINK_WEAK)     ? PIR_SYM_WEAK
                                                                : PIR_SYM_GLOBAL;
        uint32_t fn_sym = pir_obj_define_sym(c->obj, fn->name, false, sec, fn_start, 0u, bind, PIR_SYM_FUNC);
        char lfn_name[64];
        snprintf(lfn_name, sizeof(lfn_name), ".Lfn86_%u", mf->fn_index);
        uint32_t lfn_sym = pir_obj_define_sym(c->obj, lfn_name, true, sec, fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);

        /* Pre-register jump table symbols so MI_X64_SWITCH_TBL can reference them during encoding. */
        uint32_t *jt_syms = NULL;
        uint32_t ro_sec = 0u;
        if (mf->jtables.len > 0u) {
            jt_syms = (uint32_t *)calloc(mf->jtables.len, sizeof(uint32_t));
            if (!jt_syms) abort();
            ro_sec = pir_obj_get_section(c->obj, PIR_SEC_RODATA, NULL);
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                char jn[64];
                snprintf(jn, sizeof(jn), ".LJT%u_%u", mf->fn_index, j);
                jt_syms[j] = pir_obj_find_or_add_sym(c->obj, jn, true);
            }
        }
        c->jt_syms = jt_syms;
        c->jt_cnt  = mf->jtables.len;

        uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
        if (!blk_off) abort();

        for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
            c->obj->secs[sec].len = fn_start;
            c->fix_len    = 0u;
            c->local_seq  = 0u;
            c->encode_err = false;
            uint32_t rel_base = c->obj->secs[sec].reloc_len;

            for (uint32_t b = 0u; b < nb && !c->encode_err; ++b) {
                if (blk_skip[b]) continue;
                blk_off[b] = cur_pos(c);
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_skip[next_b]) next_b++;
                emit_block(c, mf, b, next_b, nb);
            }
            if (c->encode_err) break;

            bool overflow = false;
            for (uint32_t i = 0u; i < c->fix_len; ++i) {
                const I86Fixup *fx = &c->fixups[i];
                if (fx->kind == I86_FIX_REL8_LOCAL) {
                    int64_t d = (int64_t)c->local_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == I86_FIX_REL8_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == I86_FIX_REL16_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 2u);
                    if (d < -32768 || d > 32767) { c->encode_err = true; break; }
                    uint16_t u = (uint16_t)(int16_t)d;
                    c->obj->secs[sec].data[fx->pos]      = (uint8_t)(u & 0xFFu);
                    c->obj->secs[sec].data[fx->pos + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
                }
            }
            if (!overflow) break;
            c->obj->secs[sec].reloc_len = rel_base;
            c->force_long_br = true;
        }
        /* Pad code section to 2-byte alignment with NOP (0x90) so pirld never inserts 0x00 between functions. */
        if ((cur_pos(c) & 1u) != 0u) eb(c, 0x90u);

        /* Emit jump table entries in .rodata (16-bit absolute addresses via R_386_16) */
        if (!c->encode_err && mf->jtables.len > 0u) {
            pir_obj_sec_align(c->obj, ro_sec, 2u);
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                char jn[64];
                snprintf(jn, sizeof(jn), ".LJT%u_%u", mf->fn_index, j);
                pir_obj_define_sym(c->obj, jn, true, ro_sec, c->obj->secs[ro_sec].len, 0u,
                                   PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                const MJTable *jt = &mf->jtables.data[j];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    uint64_t ep = c->obj->secs[ro_sec].len;
                    pir_obj_emit_u16_le(c->obj, ro_sec, 0u);
                    int64_t off_in_fn = (int64_t)(blk_off[redir_blk(c, jt->targets[e])] - fn_start);
                    pir_obj_add_elf_reloc(c->obj, ro_sec, ep, lfn_sym, R_386_16, off_in_fn);
                }
            }
        }

        pir_obj_set_sym_size(c->obj, fn_sym, cur_pos(c) - fn_start);
        free(jt_syms);
        free(blk_off);
    }

    free(blk_redir);
    free(blk_skip);
    return !c->encode_err;
}

static bool i8086_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    I8086Ctx *c = (I8086Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, NULL);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool i8086_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    I8086Ctx *c = (I8086Ctx *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    free(c);
    em->ctx = NULL;
    return true;
}

static void i8086_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                      const PirTargetSpec *target) {
    I8086Ctx *c = (I8086Ctx *)calloc(1u, sizeof(I8086Ctx));
    if (!c) abort();
    c->out    = out;
    c->obj    = obj;
    c->target = target;
    em->ctx                = c;
    em->emit_module_header = i8086_emit_header;
    em->emit_function      = i8086_emit_function;
    em->emit_globals       = i8086_emit_globals;
    em->emit_module_footer = i8086_emit_footer;
}

void pir_i8086_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    i8086_emitter_init_common(em, out, NULL, target);
}

void pir_i8086_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    i8086_emitter_init_common(em, NULL, obj, target);
}

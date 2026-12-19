/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Microchip PIC24 / dsPIC Unified Assembly (-S) & Direct ELF32 (-c) Emitter.
 *
 * Target: pic24-unknown-elf (16-bit Modified Harvard RISC, Little-Endian,
 * 24-bit instruction words stored as 4-byte padded little-endian entries in
 * ELF .text, PC = ELF_VMA / 2, EM_DSPIC = 118, SHT_RELA).
 *
 * Register ABI:
 *   W0..W3   : caller-saved ABI args / return values (#0..#3)
 *   W4..W5   : caller-saved allocatable temporaries
 *   W6..W7   : caller-saved regalloc/emitter scratches (even pair for MUL.UU/SS)
 *   W8..W11  : callee-saved allocatable registers (paired via PUSH.D / POP.D)
 *   W12      : callee-saved scratch GP2 (only saved if touched)
 *   W13      : callee-saved Frame Pointer (FP, only saved when use_fp)
 *   W14      : downward Data Stack Pointer (SP, 2-byte aligned, [W14 + Slit10])
 *   W15      : upward Hardware Call/Return & Callee-Save Stack Pointer
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"
#include "obj/obj_fmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* PIC24 BRA condition codes (bits [19:16] of 0x3cxxxx) */
#define P24_CC_OV  0x0u
#define P24_CC_C   0x1u /* GEU (no borrow) */
#define P24_CC_Z   0x2u /* EQ */
#define P24_CC_N   0x3u
#define P24_CC_LE  0x4u
#define P24_CC_LT  0x5u
#define P24_CC_LEU 0x6u
#define P24_CC_AL  0x7u /* Unconditional BRA */
#define P24_CC_NOV 0x8u
#define P24_CC_NC  0x9u /* LTU (borrow) */
#define P24_CC_NZ  0xAu /* NE */
#define P24_CC_NN  0xBu
#define P24_CC_GT  0xCu
#define P24_CC_GE  0xDu
#define P24_CC_GTU 0xEu

/* PIC24 3-operand ALU opcode bases (bits [23:19]) */
#define P24_ALU_ADD  0x400000u
#define P24_ALU_ADDC 0x480000u
#define P24_ALU_SUB  0x500000u
#define P24_ALU_SUBB 0x580000u
#define P24_ALU_AND  0x600000u
#define P24_ALU_XOR  0x680000u
#define P24_ALU_IOR  0x700000u

/* PIC24 2-operand lit10 ALU opcode bases */
#define P24_LIT10_ADD 0xB00000u
#define P24_LIT10_SUB 0xB10000u
#define P24_LIT10_AND 0xB20000u
#define P24_LIT10_XOR 0xB28000u
#define P24_LIT10_IOR 0xB30000u

typedef enum {
    P24_FIX_BRA_LOCAL = 0,
    P24_FIX_BRA_BLK
} P24FixKind;

typedef struct {
    P24FixKind kind;
    uint64_t   pos;
    uint32_t   target;
} P24Fixup;

typedef struct {
    FILE                *out;
    PirObj              *obj;
    const PirTargetSpec *target;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            encode_err;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    P24Fixup       *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;
} Pic24Ctx;

static uint32_t wreg(MPReg r) {
    return (uint32_t)r & 15u;
}

static uint32_t redir_blk(const Pic24Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const Pic24Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

/* Pick a caller-saved scratch from {W6, W7} not colliding with avoid0..avoid2,
 * or return UINT32_MAX if both W6 and W7 are occupied. */
static uint32_t pick_scratch(uint32_t avoid0, uint32_t avoid1, uint32_t avoid2) {
    if (6u != avoid0 && 6u != avoid1 && 6u != avoid2) return 6u;
    if (7u != avoid0 && 7u != avoid1 && 7u != avoid2) return 7u;
    return UINT32_MAX;
}

/* Pick any low register W0..W5 not colliding with avoid0..avoid2 (for PUSH/POP fallback). */
static uint32_t pick_push_tmp(uint32_t avoid0, uint32_t avoid1, uint32_t avoid2) {
    for (uint32_t r = 0u; r < 6u; ++r) {
        if (r != avoid0 && r != avoid1 && r != avoid2) return r;
    }
    return 0u;
}

static uint32_t alloc_local(Pic24Ctx *c) {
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

static void add_fixup(Pic24Ctx *c, P24FixKind kind, uint64_t pos, uint32_t target) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        c->fixups = (P24Fixup *)realloc(c->fixups, (size_t)nc * sizeof(P24Fixup));
        if (!c->fixups) abort();
        c->fix_cap = nc;
    }
    c->fixups[c->fix_len].kind   = kind;
    c->fixups[c->fix_len].pos    = pos;
    c->fixups[c->fix_len].target = target;
    c->fix_len++;
}

static void emit_word(Pic24Ctx *c, uint32_t iw24) {
    if (c->obj) {
        pir_obj_emit_u32_le(c->obj, c->cur_sec, iw24 & 0x00FFFFFFu);
    }
}

static void emit_local_lbl(Pic24Ctx *c, uint32_t id) {
    if (c->out) {
        fprintf(c->out, ".Lp24_%u_%u:\n", c->cur_fn_idx, id);
    } else if (c->obj) {
        c->local_off[id] = cur_pos(c);
    }
}

static const char *cc_name(uint32_t cc) {
    switch (cc) {
        case P24_CC_OV:  return "ov";
        case P24_CC_C:   return "c";
        case P24_CC_Z:   return "z";
        case P24_CC_N:   return "n";
        case P24_CC_LE:  return "le";
        case P24_CC_LT:  return "lt";
        case P24_CC_LEU: return "leu";
        case P24_CC_AL:  return "";
        case P24_CC_NOV: return "nov";
        case P24_CC_NC:  return "nc";
        case P24_CC_NZ:  return "nz";
        case P24_CC_NN:  return "nn";
        case P24_CC_GT:  return "gt";
        case P24_CC_GE:  return "ge";
        case P24_CC_GTU: return "gtu";
        default:         return "nz";
    }
}

static uint32_t mcond_to_p24(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return P24_CC_Z;
        case MCOND_NE: return P24_CC_NZ;
        case MCOND_LT: return P24_CC_LT;
        case MCOND_LE: return P24_CC_LE;
        case MCOND_GT: return P24_CC_GT;
        case MCOND_GE: return P24_CC_GE;
        case MCOND_CC: return P24_CC_NC;
        case MCOND_LS: return P24_CC_LEU;
        case MCOND_HI: return P24_CC_GTU;
        case MCOND_CS: return P24_CC_C;
        case MCOND_MI: return P24_CC_N;
        case MCOND_PL: return P24_CC_NN;
        case MCOND_VS: return P24_CC_OV;
        case MCOND_VC: return P24_CC_NOV;
        case MCOND_P:  return P24_CC_Z;
        case MCOND_NP: return P24_CC_NZ;
    }
    return P24_CC_NZ;
}

/* =========================================================================
 * Low-Level PIC24 Instruction Emitters (Unified Text ASM + Binary 24-bit)
 * ========================================================================= */

static void p24_mov_imm(Pic24Ctx *c, uint32_t wd, uint16_t imm) {
    if (c->out) {
        fprintf(c->out, "\tmov #0x%04x, w%u\n", (unsigned)imm, wd);
    } else {
        emit_word(c, 0x200000u | ((uint32_t)imm << 4u) | wd);
    }
}

static void p24_mov_sym(Pic24Ctx *c, uint32_t wd, const char *name, int64_t off, bool is_func) {
    if (c->out) {
        fprintf(c->out, "\tmov #%s", is_func ? "handle(" : "");
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        if (off > 0) fprintf(c->out, "+%lld", (long long)off);
        else if (off < 0) fprintf(c->out, "%lld", (long long)off);
        fprintf(c->out, "%s, w%u\n", is_func ? ")" : "", wd);
    } else {
        uint64_t pos = cur_pos(c);
        emit_word(c, 0x200000u | wd);
        uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, name, false);
        uint32_t rtype   = is_func ? R_DSPIC_MOV_IMM16_PM : R_DSPIC_MOV_IMM16;
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, rtype, off);
    }
}

static void p24_mov_rr(Pic24Ctx *c, uint32_t ws, uint32_t wd, bool byte_op) {
    if (!byte_op && ws == wd) return;
    if (c->out) {
        fprintf(c->out, "\tmov%s w%u, w%u\n", byte_op ? ".b" : "", ws, wd);
    } else {
        emit_word(c, 0x780000u | (byte_op ? 0x004000u : 0u) | (wd << 7u) | ws);
    }
}

static void p24_mov_ind_ld(Pic24Ctx *c, uint32_t wb, uint32_t wd, bool byte_op) {
    if (c->out) {
        fprintf(c->out, "\tmov%s [w%u], w%u\n", byte_op ? ".b" : "", wb, wd);
    } else {
        emit_word(c, 0x780010u | (byte_op ? 0x004000u : 0u) | (wd << 7u) | wb);
    }
}

static void p24_mov_ind_st(Pic24Ctx *c, uint32_t ws, uint32_t wb, bool byte_op) {
    if (c->out) {
        fprintf(c->out, "\tmov%s w%u, [w%u]\n", byte_op ? ".b" : "", ws, wb);
    } else {
        emit_word(c, 0x780800u | (byte_op ? 0x004000u : 0u) | (wb << 7u) | ws);
    }
}

static uint32_t encode_slit10(int32_t disp) {
    uint32_t k = (uint32_t)disp & 0x3FFu;
    return (((k >> 6u) & 0xFu) << 15u) | (((k >> 3u) & 0x7u) << 11u) | ((k & 0x7u) << 4u);
}

static void p24_mov_disp_ld(Pic24Ctx *c, uint32_t wb, int32_t disp, uint32_t wd, bool byte_op) {
    if (disp == 0) {
        p24_mov_ind_ld(c, wb, wd, byte_op);
        return;
    }
    if (c->out) {
        fprintf(c->out, "\tmov%s [w%u%+d], w%u\n", byte_op ? ".b" : "", wb, disp, wd);
    } else {
        emit_word(c, 0x900000u | encode_slit10(disp) | (byte_op ? 0x004000u : 0u) | (wd << 7u) | wb);
    }
}

static void p24_mov_disp_st(Pic24Ctx *c, uint32_t ws, uint32_t wb, int32_t disp, bool byte_op) {
    if (disp == 0) {
        p24_mov_ind_st(c, ws, wb, byte_op);
        return;
    }
    if (c->out) {
        fprintf(c->out, "\tmov%s w%u, [w%u%+d]\n", byte_op ? ".b" : "", ws, wb, disp);
    } else {
        emit_word(c, 0x980000u | encode_slit10(disp) | (byte_op ? 0x004000u : 0u) | (wb << 7u) | ws);
    }
}

static void p24_push(Pic24Ctx *c, uint32_t ws) {
    if (c->out) {
        fprintf(c->out, "\tpush w%u\n", ws);
    } else {
        /* MOV Ws, [W15++] = 0x781F80 | Ws */
        emit_word(c, 0x781F80u | ws);
    }
}

static void p24_pop(Pic24Ctx *c, uint32_t wd) {
    if (c->out) {
        fprintf(c->out, "\tpop w%u\n", wd);
    } else {
        /* MOV [--W15], Wd = 0x78004F | (Wd << 7) */
        emit_word(c, 0x78004Fu | (wd << 7u));
    }
}

static void p24_push_d(Pic24Ctx *c, uint32_t ws_even) {
    if (c->out) {
        fprintf(c->out, "\tpush.d w%u\n", ws_even);
    } else {
        emit_word(c, 0xBE9F80u | (ws_even & 0xEu));
    }
}

static void p24_pop_d(Pic24Ctx *c, uint32_t wd_even) {
    if (c->out) {
        fprintf(c->out, "\tpop.d w%u\n", wd_even);
    } else {
        emit_word(c, 0xBE004Fu | ((wd_even & 0xEu) << 7u));
    }
}

static const char *alu_mnem(uint32_t base) {
    switch (base) {
        case P24_ALU_ADD:  return "add";
        case P24_ALU_ADDC: return "addc";
        case P24_ALU_SUB:  return "sub";
        case P24_ALU_SUBB: return "subb";
        case P24_ALU_AND:  return "and";
        case P24_ALU_XOR:  return "xor";
        case P24_ALU_IOR:  return "ior";
        default:           return "add";
    }
}

static void p24_alu_rrr(Pic24Ctx *c, uint32_t base, uint32_t wb, uint32_t ws, uint32_t wd, bool byte_op) {
    if (c->out) {
        fprintf(c->out, "\t%s%s w%u, w%u, w%u\n", alu_mnem(base), byte_op ? ".b" : "", wb, ws, wd);
    } else {
        emit_word(c, base | (wb << 15u) | (byte_op ? 0x004000u : 0u) | (wd << 7u) | ws);
    }
}

static void p24_alu_r_lit5(Pic24Ctx *c, uint32_t base, uint32_t wb, uint32_t lit5, uint32_t wd, bool byte_op) {
    if (c->out) {
        fprintf(c->out, "\t%s%s w%u, #%u, w%u\n", alu_mnem(base), byte_op ? ".b" : "", wb, lit5 & 31u, wd);
    } else {
        emit_word(c, base | (wb << 15u) | (byte_op ? 0x004000u : 0u) | (wd << 7u) | 0x60u | (lit5 & 31u));
    }
}

static void p24_alu_lit10(Pic24Ctx *c, uint32_t lit10_base, uint32_t lit10, uint32_t wd, bool byte_op) {
    const char *m = (lit10_base == P24_LIT10_ADD) ? "add"
                  : (lit10_base == P24_LIT10_SUB) ? "sub"
                  : (lit10_base == P24_LIT10_AND) ? "and"
                  : (lit10_base == P24_LIT10_XOR) ? "xor" : "ior";
    if (c->out) {
        fprintf(c->out, "\t%s%s #%u, w%u\n", m, byte_op ? ".b" : "", lit10 & 1023u, wd);
    } else {
        emit_word(c, lit10_base | (byte_op ? 0x004000u : 0u) | ((lit10 & 1023u) << 4u) | wd);
    }
}

static void p24_unary(Pic24Ctx *c, const char *mnem, uint32_t op_base, uint32_t ws, uint32_t wd, bool byte_op) {
    if (c->out) {
        fprintf(c->out, "\t%s%s w%u, w%u\n", mnem, byte_op ? ".b" : "", ws, wd);
    } else {
        emit_word(c, op_base | (byte_op ? 0x004000u : 0u) | (wd << 7u) | ws);
    }
}

static void p24_se(Pic24Ctx *c, uint32_t ws, uint32_t wd) {
    if (c->out) fprintf(c->out, "\tse w%u, w%u\n", ws, wd);
    else emit_word(c, 0xFB0000u | (wd << 7u) | ws);
}

static void p24_ze(Pic24Ctx *c, uint32_t ws, uint32_t wd) {
    if (c->out) fprintf(c->out, "\tze w%u, w%u\n", ws, wd);
    else emit_word(c, 0xFB8000u | (wd << 7u) | ws);
}

static void p24_swap(Pic24Ctx *c, uint32_t wn) {
    if (c->out) fprintf(c->out, "\tswap w%u\n", wn);
    else emit_word(c, 0xFD0000u | wn);
}

static void p24_exch(Pic24Ctx *c, uint32_t ws, uint32_t wd) {
    if (c->out) fprintf(c->out, "\texch w%u, w%u\n", ws, wd);
    else emit_word(c, 0xFD8000u | (wd << 7u) | ws);
}

static void p24_ff1(Pic24Ctx *c, bool from_left, uint32_t ws, uint32_t wd) {
    if (c->out) fprintf(c->out, "\t%s w%u, w%u\n", from_left ? "ff1l" : "ff1r", ws, wd);
    else emit_word(c, (from_left ? 0xCF0000u : 0xCF8000u) | (wd << 7u) | ws);
}

static void p24_mul(Pic24Ctx *c, bool is_signed, uint32_t wb, uint32_t ws, uint32_t wd_even) {
    if (c->out) {
        fprintf(c->out, "\tmul.%s w%u, w%u, w%u\n", is_signed ? "ss" : "uu", wb, ws, wd_even);
    } else {
        uint32_t su = is_signed ? 3u : 0u;
        emit_word(c, 0xB80000u | (wb << 15u) | (su << 13u) | ((wd_even & 0xEu) << 7u) | ws);
    }
}

static void p24_repeat(Pic24Ctx *c, uint32_t lit14) {
    if (c->out) fprintf(c->out, "\trepeat #%u\n", lit14 & 0x3FFFu);
    else emit_word(c, 0x090000u | (lit14 & 0x3FFFu));
}

static void p24_div(Pic24Ctx *c, bool is_signed, uint32_t wm, uint32_t wn) {
    if (c->out) fprintf(c->out, "\tdiv.%s w%u, w%u\n", is_signed ? "s" : "u", wm, wn);
    else emit_word(c, 0xD80000u | (is_signed ? 0x000800u : 0u) | (wm << 7u) | wn);
}

static void p24_shift_imm(Pic24Ctx *c, uint32_t kind, uint32_t wb, uint32_t lit4, uint32_t wd) {
    /* kind: 0=SL, 1=LSR, 2=ASR */
    const char *m = (kind == 0u) ? "sl" : (kind == 1u) ? "lsr" : "asr";
    if (c->out) {
        fprintf(c->out, "\t%s w%u, #%u, w%u\n", m, wb, lit4 & 15u, wd);
    } else if (kind == 0u) {
        emit_word(c, 0xDD8000u | (wb << 11u) | (wd << 7u) | (lit4 & 15u));
    } else {
        uint32_t asr_bit = (kind == 2u) ? 0x008000u : 0u;
        emit_word(c, 0xDE0040u | asr_bit | (wb << 11u) | (wd << 7u) | (lit4 & 15u));
    }
}

static void p24_shift_reg(Pic24Ctx *c, uint32_t kind, uint32_t wb, uint32_t wns, uint32_t wd) {
    const char *m = (kind == 0u) ? "sl" : (kind == 1u) ? "lsr" : "asr";
    if (c->out) {
        fprintf(c->out, "\t%s w%u, w%u, w%u\n", m, wb, wns, wd);
    } else if (kind == 0u) {
        emit_word(c, 0xDD0000u | (wb << 11u) | (wd << 7u) | wns);
    } else {
        uint32_t asr_bit = (kind == 2u) ? 0x008000u : 0u;
        emit_word(c, 0xDE0000u | asr_bit | (wb << 11u) | (wd << 7u) | wns);
    }
}

static void p24_cp_rr(Pic24Ctx *c, uint32_t wb, uint32_t ws, bool byte_op) {
    if (c->out) fprintf(c->out, "\tcp%s w%u, w%u\n", byte_op ? ".b" : "", wb, ws);
    else emit_word(c, 0xE10000u | (wb << 11u) | (byte_op ? 0x000400u : 0u) | ws);
}

static void p24_cp_lit5(Pic24Ctx *c, uint32_t wb, uint32_t lit5, bool byte_op) {
    if (c->out) fprintf(c->out, "\tcp%s w%u, #%u\n", byte_op ? ".b" : "", wb, lit5 & 31u);
    else emit_word(c, 0xE10060u | (wb << 11u) | (byte_op ? 0x000400u : 0u) | (lit5 & 31u));
}

static void p24_cp0(Pic24Ctx *c, uint32_t ws, bool byte_op) {
    if (c->out) fprintf(c->out, "\tcp0%s w%u\n", byte_op ? ".b" : "", ws);
    else emit_word(c, 0xE00000u | (byte_op ? 0x004000u : 0u) | ws);
}

static void p24_bra_local(Pic24Ctx *c, uint32_t cc, uint32_t lid) {
    if (c->out) {
        if (cc == P24_CC_AL) fprintf(c->out, "\tbra .Lp24_%u_%u\n", c->cur_fn_idx, lid);
        else fprintf(c->out, "\tbra %s, .Lp24_%u_%u\n", cc_name(cc), c->cur_fn_idx, lid);
    } else {
        uint64_t pos = cur_pos(c);
        emit_word(c, 0x300000u | ((cc & 0xFu) << 16u));
        add_fixup(c, P24_FIX_BRA_LOCAL, pos, lid);
    }
}

static void p24_bra_blk(Pic24Ctx *c, uint32_t cc, uint32_t blk_id) {
    uint32_t t = redir_blk(c, blk_id);
    if (c->out) {
        if (cc == P24_CC_AL) fprintf(c->out, "\tbra .LBB%u_%u\n", c->cur_fn_idx, t);
        else fprintf(c->out, "\tbra %s, .LBB%u_%u\n", cc_name(cc), c->cur_fn_idx, t);
    } else {
        uint64_t pos = cur_pos(c);
        emit_word(c, 0x300000u | ((cc & 0xFu) << 16u));
        add_fixup(c, P24_FIX_BRA_BLK, pos, t);
    }
}

static void p24_bra_reg(Pic24Ctx *c, uint32_t wn) {
    if (c->out) fprintf(c->out, "\tbra w%u\n", wn);
    else emit_word(c, 0x0C0000u | wn);
}

static void p24_call_sym(Pic24Ctx *c, const char *name) {
    if (c->out) {
        fprintf(c->out, "\tcall ");
        pir_asm_emit_sym(c->out, c->target, name, NULL, NULL);
        fprintf(c->out, "\n");
    } else {
        uint64_t pos = cur_pos(c);
        emit_word(c, 0x020000u);
        emit_word(c, 0x000000u);
        uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, name, false);
        pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_DSPIC_CALL23, 0);
    }
}

static void p24_call_reg(Pic24Ctx *c, uint32_t wn) {
    if (c->out) fprintf(c->out, "\tcall w%u\n", wn);
    else emit_word(c, 0x010000u | wn);
}

static void p24_return(Pic24Ctx *c) {
    if (c->out) fprintf(c->out, "\treturn\n");
    else emit_word(c, 0x060000u);
}

static void p24_disi(Pic24Ctx *c, uint32_t count) {
    if (c->out) fprintf(c->out, "\tdisi #%u\n", count & 0x3FFFu);
    else emit_word(c, 0xFC0000u | (count & 0x3FFFu));
}

static void p24_break(Pic24Ctx *c) {
    if (c->out) fprintf(c->out, "\tbreak\n");
    else emit_word(c, 0xDA4000u);
}

/* =========================================================================
 * Compound MIR Instruction Lowering
 * ========================================================================= */

static void emit_alu_imm(Pic24Ctx *c, uint32_t alu_base, uint32_t lit10_base,
                         uint32_t wd, uint32_t ws, int64_t imm_raw, bool byte_op) {
    uint16_t uimm = byte_op ? (uint16_t)(imm_raw & 0xFF) : (uint16_t)(imm_raw & 0xFFFF);
    if (alu_base == P24_ALU_ADD) {
        if (uimm == 0u) { p24_mov_rr(c, ws, wd, byte_op); return; }
        if (uimm == 1u) { p24_unary(c, "inc", 0xEC0000u, ws, wd, byte_op); return; }
        if (!byte_op && uimm == 2u) { p24_unary(c, "inc2", 0xEC8000u, ws, wd, false); return; }
        if ((!byte_op && uimm == 0xFFFFu) || (byte_op && uimm == 0xFFu)) {
            p24_unary(c, "dec", 0xED0000u, ws, wd, byte_op);
            return;
        }
        if (!byte_op && uimm == 0xFFFEu) { p24_unary(c, "dec2", 0xED8000u, ws, wd, false); return; }
        if (uimm <= 31u) { p24_alu_r_lit5(c, P24_ALU_ADD, ws, uimm, wd, byte_op); return; }
        uint16_t neg = byte_op ? (uint16_t)((0u - uimm) & 0xFFu) : (uint16_t)(0u - uimm);
        if (neg <= 31u) { p24_alu_r_lit5(c, P24_ALU_SUB, ws, neg, wd, byte_op); return; }
        if (wd == ws && uimm <= 1023u) { p24_alu_lit10(c, P24_LIT10_ADD, uimm, wd, byte_op); return; }
        if (wd == ws && neg <= 1023u)  { p24_alu_lit10(c, P24_LIT10_SUB, neg, wd, byte_op); return; }
    } else if (alu_base == P24_ALU_XOR &&
               ((!byte_op && uimm == 0xFFFFu) || (byte_op && uimm == 0xFFu))) {
        p24_unary(c, "com", 0xEB0000u, ws, wd, byte_op);
        return;
    } else {
        if (uimm <= 31u) { p24_alu_r_lit5(c, alu_base, ws, uimm, wd, byte_op); return; }
        if (wd == ws && uimm <= 1023u) { p24_alu_lit10(c, lit10_base, uimm, wd, byte_op); return; }
    }
    uint32_t t = (wd != ws) ? wd : pick_scratch(ws, wd, 16u);
    bool pushed = false;
    if (t == UINT32_MAX) {
        t = pick_push_tmp(ws, wd, 16u);
        p24_push(c, t);
        pushed = true;
    }
    p24_mov_imm(c, t, uimm);
    p24_alu_rrr(c, alu_base, ws, t, wd, byte_op);
    if (pushed) p24_pop(c, t);
}

static void emit_cmp_op(Pic24Ctx *c, uint32_t wl, const MOperand *rhs, bool byte_op) {
    if (rhs->kind == MOP_IMM) {
        uint16_t uimm = byte_op ? (uint16_t)(rhs->u.imm & 0xFF) : (uint16_t)(rhs->u.imm & 0xFFFF);
        if (uimm == 0u) {
            p24_cp0(c, wl, byte_op);
        } else if (uimm <= 31u) {
            p24_cp_lit5(c, wl, uimm, byte_op);
        } else {
            uint32_t t = pick_scratch(wl, 16u, 16u);
            p24_mov_imm(c, t, uimm);
            p24_cp_rr(c, wl, t, byte_op);
        }
    } else {
        p24_cp_rr(c, wl, wreg(rhs->u.preg), byte_op);
    }
}

static void emit_bitop(Pic24Ctx *c, const MInst *ins) {
    uint32_t wd = wreg(ins->ops[0].u.preg);
    uint32_t ws = wreg(ins->ops[1].u.preg);
    bool b8 = (ins->width == 1u);

    switch (ins->aux_id) {
        case 0u: /* CLZ */
        case 1u: /* CTZ */ {
            bool is_clz = (ins->aux_id == 0u);
            uint32_t src = ws;
            if (b8) {
                uint32_t t = (wd != ws) ? wd : pick_scratch(ws, wd, 16u);
                p24_ze(c, ws, t);
                src = t;
            }
            uint32_t l_nz   = alloc_local(c);
            uint32_t l_done = alloc_local(c);
            p24_ff1(c, is_clz, src, wd);
            p24_bra_local(c, P24_CC_NC, l_nz);
            p24_mov_imm(c, wd, b8 ? 8u : 16u);
            p24_bra_local(c, P24_CC_AL, l_done);
            emit_local_lbl(c, l_nz);
            if (b8 && is_clz) {
                p24_alu_r_lit5(c, P24_ALU_SUB, wd, 9u, wd, false);
            } else {
                p24_unary(c, "dec", 0xED0000u, wd, wd, false);
            }
            emit_local_lbl(c, l_done);
            break;
        }
        case 2u: /* BSWAP */
            p24_mov_rr(c, ws, wd, false);
            if (!b8) p24_swap(c, wd);
            break;
        case 3u: /* POPCNT (16-bit SWAR using W6, W7, and mask tmp) */ {
            uint32_t tm = (wd != 6u && wd != 7u) ? wd : pick_push_tmp(6u, 7u, wd);
            bool pushed = (tm != wd);
            if (pushed) p24_push(c, tm);
            if (b8) p24_ze(c, ws, 6u);
            else    p24_mov_rr(c, ws, 6u, false);
            /* w6 = w6 - ((w6 >> 1) & 0x5555) */
            p24_shift_imm(c, 1u, 6u, 1u, 7u);
            p24_mov_imm(c, tm, 0x5555u);
            p24_alu_rrr(c, P24_ALU_AND, 7u, tm, 7u, false);
            p24_alu_rrr(c, P24_ALU_SUB, 6u, 7u, 6u, false);
            /* w6 = (w6 & 0x3333) + ((w6 >> 2) & 0x3333) */
            p24_shift_imm(c, 1u, 6u, 2u, 7u);
            p24_mov_imm(c, tm, 0x3333u);
            p24_alu_rrr(c, P24_ALU_AND, 6u, tm, 6u, false);
            p24_alu_rrr(c, P24_ALU_AND, 7u, tm, 7u, false);
            p24_alu_rrr(c, P24_ALU_ADD, 6u, 7u, 6u, false);
            /* w6 = (w6 + (w6 >> 4)) & 0x0F0F */
            p24_shift_imm(c, 1u, 6u, 4u, 7u);
            p24_alu_rrr(c, P24_ALU_ADD, 6u, 7u, 6u, false);
            p24_mov_imm(c, tm, 0x0F0Fu);
            p24_alu_rrr(c, P24_ALU_AND, 6u, tm, 6u, false);
            /* wd = (w6 + (w6 >> 8)) & 0x001F */
            p24_shift_imm(c, 1u, 6u, 8u, 7u);
            p24_alu_rrr(c, P24_ALU_ADD, 6u, 7u, wd, false);
            p24_alu_r_lit5(c, P24_ALU_AND, wd, 31u, wd, false);
            if (pushed) p24_pop(c, tm);
            break;
        }
        case 6u: /* ROTLI */
        case 7u: /* ROTRI */ {
            bool is_r = (ins->aux_id == 7u);
            uint32_t bits = b8 ? 8u : 16u;
            uint32_t k    = (uint32_t)ins->ops[2].u.imm & (bits - 1u);
            if (k == 0u) {
                if (b8) p24_ze(c, ws, wd);
                else    p24_mov_rr(c, ws, wd, false);
                break;
            }
            if (!b8 && k == 8u) {
                p24_mov_rr(c, ws, wd, false);
                p24_swap(c, wd);
                break;
            }
            uint32_t kl = is_r ? (bits - k) : k;
            uint32_t kr = bits - kl;
            if (b8) p24_ze(c, ws, 6u);
            else    p24_mov_rr(c, ws, 6u, false);
            p24_shift_imm(c, 0u, 6u, kl, 7u);
            p24_shift_imm(c, 1u, 6u, kr, 6u);
            p24_alu_rrr(c, P24_ALU_IOR, 6u, 7u, wd, false);
            if (b8) p24_ze(c, wd, wd);
            break;
        }
        case 4u: /* ROTL (reg) */
        case 5u: /* ROTR (reg) */ {
            bool is_r = (ins->aux_id == 5u);
            uint32_t bits = b8 ? 8u : 16u;
            uint32_t wa   = wreg(ins->ops[2].u.preg);
            /* Move (ws, wa) -> (w6, w7) safely without clobbering either input. */
            if (ws == 7u && wa == 6u) {
                p24_exch(c, 6u, 7u);
            } else if (ws == 7u) {
                p24_mov_rr(c, 7u, 6u, false);
                p24_mov_rr(c, wa, 7u, false);
            } else if (wa == 6u) {
                p24_mov_rr(c, 6u, 7u, false);
                p24_mov_rr(c, ws, 6u, false);
            } else {
                p24_mov_rr(c, ws, 6u, false);
                p24_mov_rr(c, wa, 7u, false);
            }
            if (b8) p24_ze(c, 6u, 6u);
            p24_alu_r_lit5(c, P24_ALU_AND, 7u, bits - 1u, 7u, false);
            uint32_t l_done = alloc_local(c);
            p24_cp0(c, 7u, false);
            p24_bra_local(c, P24_CC_Z, l_done);
            uint32_t tmp = pick_push_tmp(wd, 6u, 7u);
            p24_push(c, tmp);
            uint32_t l_sh = is_r ? 1u : 0u;
            uint32_t r_sh = is_r ? 0u : 1u;
            p24_mov_imm(c, tmp, (uint16_t)bits);
            p24_alu_rrr(c, P24_ALU_SUB, tmp, 7u, tmp, false); /* tmp = bits - k */
            p24_shift_reg(c, l_sh, 6u, 7u, 7u);               /* w7 = src << k (or >> k) */
            p24_shift_reg(c, r_sh, 6u, tmp, 6u);              /* w6 = src >> (bits-k) */
            p24_alu_rrr(c, P24_ALU_IOR, 6u, 7u, 6u, false);
            p24_pop(c, tmp);
            emit_local_lbl(c, l_done);
            if (b8) p24_ze(c, 6u, wd);
            else    p24_mov_rr(c, 6u, wd, false);
            break;
        }
        default:
            break;
    }
}

static void emit_atomic_rmw(Pic24Ctx *c, const MInst *ins) {
    uint32_t wd  = wreg(ins->ops[0].u.preg);
    uint32_t wp  = wreg(ins->ops[1].u.preg);
    uint32_t wv  = wreg(ins->ops[2].u.preg);
    bool b8      = (ins->width == 1u);
    uint32_t tmp = pick_scratch(wd, wp, wv);
    bool pushed  = false;
    if (tmp == UINT32_MAX) {
        tmp = pick_push_tmp(wd, wp, wv);
        p24_push(c, tmp);
        pushed = true;
    }

    p24_disi(c, 16u);
    p24_mov_ind_ld(c, wp, wd, b8);
    if (b8) p24_ze(c, wd, wd);

    switch ((PirRmwOp)ins->aux_id) {
        case PIR_RMW_XCHG:
            p24_mov_rr(c, wv, tmp, false);
            break;
        case PIR_RMW_ADD:
            p24_alu_rrr(c, P24_ALU_ADD, wd, wv, tmp, b8);
            break;
        case PIR_RMW_SUB:
            p24_alu_rrr(c, P24_ALU_SUB, wd, wv, tmp, b8);
            break;
        case PIR_RMW_AND:
            p24_alu_rrr(c, P24_ALU_AND, wd, wv, tmp, b8);
            break;
        case PIR_RMW_OR:
            p24_alu_rrr(c, P24_ALU_IOR, wd, wv, tmp, b8);
            break;
        case PIR_RMW_XOR:
            p24_alu_rrr(c, P24_ALU_XOR, wd, wv, tmp, b8);
            break;
        case PIR_RMW_NAND:
            p24_alu_rrr(c, P24_ALU_AND, wd, wv, tmp, b8);
            p24_unary(c, "com", 0xEB0000u, tmp, tmp, b8);
            break;
        case PIR_RMW_MIN_S:
        case PIR_RMW_MAX_S:
        case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_U: {
            uint32_t l_keep = alloc_local(c);
            uint32_t cc = (ins->aux_id == PIR_RMW_MIN_S) ? P24_CC_LE
                        : (ins->aux_id == PIR_RMW_MAX_S) ? P24_CC_GE
                        : (ins->aux_id == PIR_RMW_MIN_U) ? P24_CC_LEU : P24_CC_C;
            p24_mov_rr(c, wd, tmp, false);
            p24_cp_rr(c, wd, wv, b8);
            p24_bra_local(c, cc, l_keep);
            p24_mov_rr(c, wv, tmp, false);
            emit_local_lbl(c, l_keep);
            break;
        }
    }
    p24_mov_ind_st(c, tmp, wp, b8);
    if (pushed) p24_pop(c, tmp);
}

static void emit_mir_inst(Pic24Ctx *c, const MFunc *mf, const MInst *ins,
                          bool invert_br, uint32_t inv_tgt) {
    bool b8 = (ins->width == 1u);
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI:
            p24_mov_imm(c, wreg(ins->ops[0].u.preg), (uint16_t)ins->ops[1].u.imm);
            return;

        case MI_AVR_MOV:
            p24_mov_rr(c, wreg(ins->ops[1].u.preg), wreg(ins->ops[0].u.preg), false);
            return;

        case MI_AVR_SYM_ADDR:
            p24_mov_sym(c, wreg(ins->ops[0].u.preg), ins->ops[1].u.sym.name,
                        ins->ops[1].u.sym.offset, ins->ops[1].u.sym.is_func);
            return;

        case MI_AVR_LD: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t wb = wreg(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (disp >= -512 && disp <= 511) {
                p24_mov_disp_ld(c, wb, disp, wd, b8);
            } else if (wd != wb) {
                p24_mov_imm(c, wd, (uint16_t)disp);
                p24_alu_rrr(c, P24_ALU_ADD, wb, wd, wd, false);
                p24_mov_ind_ld(c, wd, wd, b8);
            } else {
                uint32_t t = pick_scratch(wd, wb, 16u);
                p24_mov_imm(c, t, (uint16_t)disp);
                p24_alu_rrr(c, P24_ALU_ADD, wb, t, t, false);
                p24_mov_ind_ld(c, t, wd, b8);
            }
            if (b8) {
                if (ins->is_signed) p24_se(c, wd, wd);
                else                p24_ze(c, wd, wd);
            }
            return;
        }

        case MI_AVR_ST: {
            uint32_t ws = wreg(ins->ops[0].u.preg);
            uint32_t wb = wreg(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (disp >= -512 && disp <= 511) {
                p24_mov_disp_st(c, ws, wb, disp, b8);
            } else {
                uint32_t t = pick_scratch(ws, wb, 16u);
                bool pushed = false;
                if (t == UINT32_MAX) {
                    t = pick_push_tmp(ws, wb, 16u);
                    p24_push(c, t);
                    pushed = true;
                }
                p24_mov_imm(c, t, (uint16_t)disp);
                p24_alu_rrr(c, P24_ALU_ADD, wb, t, t, false);
                p24_mov_ind_st(c, ws, t, b8);
                if (pushed) p24_pop(c, t);
            }
            return;
        }

        case MI_AVR_PUSH:
            p24_push(c, wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_POP:
            p24_pop(c, wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_IN_SP:
            p24_mov_rr(c, 14u, wreg(ins->ops[0].u.preg), false);
            return;

        case MI_AVR_OUT_SP:
            p24_mov_rr(c, wreg(ins->ops[0].u.preg), 14u, false);
            return;

        case MI_AVR_ADJ_SP: {
            int32_t adj = (int32_t)(int16_t)ins->ops[0].u.imm;
            if (adj == 0) return;
            if (adj > 0 && adj <= 1023) {
                p24_alu_lit10(c, P24_LIT10_ADD, (uint32_t)adj, 14u, false);
            } else if (adj < 0 && -adj <= 1023) {
                p24_alu_lit10(c, P24_LIT10_SUB, (uint32_t)(-adj), 14u, false);
            } else {
                p24_mov_imm(c, 6u, (uint16_t)adj);
                p24_alu_rrr(c, P24_ALU_ADD, 14u, 6u, 14u, false);
            }
            return;
        }

        case MI_AVR_ADD:
            p24_alu_rrr(c, P24_ALU_ADD, wreg(ins->ops[1].u.preg), wreg(ins->ops[2].u.preg),
                        wreg(ins->ops[0].u.preg), b8);
            return;

        case MI_AVR_SUB:
            p24_alu_rrr(c, P24_ALU_SUB, wreg(ins->ops[1].u.preg), wreg(ins->ops[2].u.preg),
                        wreg(ins->ops[0].u.preg), b8);
            return;

        case MI_AVR_AND:
            p24_alu_rrr(c, P24_ALU_AND, wreg(ins->ops[1].u.preg), wreg(ins->ops[2].u.preg),
                        wreg(ins->ops[0].u.preg), b8);
            return;

        case MI_AVR_OR:
            p24_alu_rrr(c, P24_ALU_IOR, wreg(ins->ops[1].u.preg), wreg(ins->ops[2].u.preg),
                        wreg(ins->ops[0].u.preg), b8);
            return;

        case MI_AVR_XOR:
            p24_alu_rrr(c, P24_ALU_XOR, wreg(ins->ops[1].u.preg), wreg(ins->ops[2].u.preg),
                        wreg(ins->ops[0].u.preg), b8);
            return;

        case MI_AVR_ADDI:
            emit_alu_imm(c, P24_ALU_ADD, P24_LIT10_ADD,
                         wreg(ins->ops[0].u.preg), wreg(ins->ops[1].u.preg), ins->ops[2].u.imm, b8);
            return;

        case MI_AVR_ANDI:
            emit_alu_imm(c, P24_ALU_AND, P24_LIT10_AND,
                         wreg(ins->ops[0].u.preg), wreg(ins->ops[1].u.preg), ins->ops[2].u.imm, b8);
            return;

        case MI_AVR_ORI:
            emit_alu_imm(c, P24_ALU_IOR, P24_LIT10_IOR,
                         wreg(ins->ops[0].u.preg), wreg(ins->ops[1].u.preg), ins->ops[2].u.imm, b8);
            return;

        case MI_AVR_XORI:
            emit_alu_imm(c, P24_ALU_XOR, P24_LIT10_XOR,
                         wreg(ins->ops[0].u.preg), wreg(ins->ops[1].u.preg), ins->ops[2].u.imm, b8);
            return;

        case MI_AVR_MUL: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t wl = wreg(ins->ops[1].u.preg);
            uint32_t wr = wreg(ins->ops[2].u.preg);
            p24_mul(c, false, wl, wr, 6u);
            p24_mov_rr(c, 6u, wd, false);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            uint32_t dlo = wreg(ins->ops[0].u.preg);
            uint32_t dhi = wreg(ins->ops[1].u.preg);
            uint32_t wl  = wreg(ins->ops[2].u.preg);
            uint32_t wr  = wreg(ins->ops[3].u.preg);
            p24_mul(c, ins->is_signed, wl, wr, 6u);
            if (dlo == 7u && dhi == 6u) {
                p24_exch(c, 6u, 7u);
            } else if (dlo == 7u) {
                p24_mov_rr(c, 7u, dhi, false);
                p24_mov_rr(c, 6u, dlo, false);
            } else {
                p24_mov_rr(c, 6u, dlo, false);
                p24_mov_rr(c, 7u, dhi, false);
            }
            return;
        }

        case MI_AVR_UDIV: {
            uint32_t wd  = wreg(ins->ops[0].u.preg);
            uint32_t wl  = wreg(ins->ops[1].u.preg);
            uint32_t wr  = wreg(ins->ops[2].u.preg);
            bool is_rem  = (ins->aux_id != 0u);
            /* Move (wl, wr) -> (w6, w7) safely without clobbering either input or W12. */
            if (wl == 7u && wr == 6u) {
                p24_exch(c, 6u, 7u);
            } else if (wl == 7u) {
                p24_mov_rr(c, 7u, 6u, false);
                p24_mov_rr(c, wr, 7u, false);
            } else if (wr == 6u) {
                p24_mov_rr(c, 6u, 7u, false);
                p24_mov_rr(c, wl, 6u, false);
            } else {
                p24_mov_rr(c, wl, 6u, false);
                p24_mov_rr(c, wr, 7u, false);
            }
            if (b8 && !ins->is_signed) {
                p24_ze(c, 6u, 6u);
                p24_ze(c, 7u, 7u);
            }
            if (wd == 0u)      p24_push(c, 1u);
            else if (wd == 1u) p24_push(c, 0u);
            else               p24_push_d(c, 0u);

            p24_repeat(c, 17u);
            p24_div(c, ins->is_signed, 6u, 7u);
            p24_mov_rr(c, is_rem ? 1u : 0u, wd, false);

            if (wd == 0u)      p24_pop(c, 1u);
            else if (wd == 1u) p24_pop(c, 0u);
            else               p24_pop_d(c, 0u);
            return;
        }

        case MI_AVR_SHLI:
            p24_shift_imm(c, 0u, wreg(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm & (b8 ? 7u : 15u),
                          wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t ws = wreg(ins->ops[1].u.preg);
            uint32_t k  = (uint32_t)ins->ops[2].u.imm & (b8 ? 7u : 15u);
            uint32_t src = ws;
            if (b8) {
                uint32_t t = (wd != ws) ? wd : pick_scratch(ws, wd, 16u);
                if (ins->op == MI_AVR_SARI) p24_se(c, ws, t);
                else                        p24_ze(c, ws, t);
                src = t;
            }
            p24_shift_imm(c, (ins->op == MI_AVR_SARI) ? 2u : 1u, src, k, wd);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t ws = wreg(ins->ops[1].u.preg);
            uint32_t wa = wreg(ins->ops[2].u.preg);
            uint32_t kind = (ins->op == MI_AVR_SHL) ? 0u : (ins->op == MI_AVR_SHR) ? 1u : 2u;
            /* Move (ws, wa) -> (w6, w7) safely without clobbering either input or W12. */
            if (ws == 7u && wa == 6u) {
                p24_exch(c, 6u, 7u);
            } else if (ws == 7u) {
                p24_mov_rr(c, 7u, 6u, false);
                p24_mov_rr(c, wa, 7u, false);
            } else if (wa == 6u) {
                p24_mov_rr(c, 6u, 7u, false);
                p24_mov_rr(c, ws, 6u, false);
            } else {
                p24_mov_rr(c, ws, 6u, false);
                p24_mov_rr(c, wa, 7u, false);
            }
            p24_alu_r_lit5(c, P24_ALU_AND, 7u, b8 ? 7u : 15u, 7u, false);
            if (b8 && kind != 0u) {
                if (kind == 2u) p24_se(c, 6u, 6u);
                else            p24_ze(c, 6u, 6u);
            }
            p24_shift_reg(c, kind, 6u, 7u, wd);
            return;
        }

        case MI_AVR_SEXT8:
            p24_se(c, wreg(ins->ops[1].u.preg), wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_ZEXT8:
            p24_ze(c, wreg(ins->ops[1].u.preg), wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_BITOP:
            emit_bitop(c, ins);
            return;

        case MI_AVR_CMP_SET: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t wl = wreg(ins->ops[1].u.preg);
            uint32_t cc = mcond_to_p24(ins->ops[3].u.cond);
            uint32_t l_done = alloc_local(c);
            emit_cmp_op(c, wl, &ins->ops[2], b8);
            p24_mov_imm(c, wd, 1u);
            p24_bra_local(c, cc, l_done);
            p24_mov_imm(c, wd, 0u);
            emit_local_lbl(c, l_done);
            return;
        }

        case MI_AVR_SELECT: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t wc = wreg(ins->ops[1].u.preg);
            uint32_t wt = wreg(ins->ops[2].u.preg);
            uint32_t wf = wreg(ins->ops[3].u.preg);
            uint32_t l_done = alloc_local(c);
            p24_cp0(c, wc, true);
            if (wd == wt) {
                p24_bra_local(c, P24_CC_NZ, l_done);
                p24_mov_rr(c, wf, wd, false);
            } else if (wd == wf) {
                p24_bra_local(c, P24_CC_Z, l_done);
                p24_mov_rr(c, wt, wd, false);
            } else {
                p24_mov_rr(c, wf, wd, false);
                p24_bra_local(c, P24_CC_Z, l_done);
                p24_mov_rr(c, wt, wd, false);
            }
            emit_local_lbl(c, l_done);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            uint32_t wd = wreg(ins->ops[0].u.preg);
            uint32_t wp = wreg(ins->ops[1].u.preg);
            p24_disi(c, 2u);
            p24_mov_ind_ld(c, wp, wd, b8);
            if (b8) p24_ze(c, wd, wd);
            return;
        }

        case MI_AVR_ATOMIC_ST:
            p24_disi(c, 1u);
            p24_mov_ind_st(c, wreg(ins->ops[0].u.preg), wreg(ins->ops[1].u.preg), b8);
            return;

        case MI_AVR_ATOMIC_RMW:
            emit_atomic_rmw(c, ins);
            return;

        case MI_AVR_ATOMIC_CAS: {
            /* Fixed regs from emb16_isel: old=W0, ok=W1, ptr=W2, exp=W3, des=W8 */
            uint32_t wold = wreg(ins->ops[0].u.preg);
            uint32_t wok  = wreg(ins->ops[1].u.preg);
            uint32_t wptr = wreg(ins->ops[2].u.preg);
            uint32_t wexp = wreg(ins->ops[3].u.preg);
            uint32_t wdes = wreg(ins->ops[4].u.preg);
            uint32_t l_ne = alloc_local(c);
            p24_disi(c, 10u);
            p24_mov_ind_ld(c, wptr, wold, b8);
            if (b8) p24_ze(c, wold, wold);
            p24_mov_imm(c, wok, 0u);
            p24_cp_rr(c, wold, wexp, b8);
            p24_bra_local(c, P24_CC_NZ, l_ne);
            p24_mov_ind_st(c, wdes, wptr, b8);
            p24_mov_imm(c, wok, 1u);
            emit_local_lbl(c, l_ne);
            return;
        }

        case MI_AVR_JMP:
            p24_bra_blk(c, P24_CC_AL, ins->ops[0].u.block_id);
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            bool is_nz = (ins->op == MI_AVR_BR_NZ);
            uint32_t cc = (invert_br ? !is_nz : is_nz) ? P24_CC_NZ : P24_CC_Z;
            uint32_t tgt = invert_br ? inv_tgt : ins->ops[1].u.block_id;
            p24_cp0(c, wreg(ins->ops[0].u.preg), b8);
            p24_bra_blk(c, cc, tgt);
            return;
        }

        case MI_AVR_BR_CMP: {
            MCond mc = invert_br ? pir_asm_invert_cond(ins->ops[2].u.cond) : ins->ops[2].u.cond;
            uint32_t tgt = invert_br ? inv_tgt : ins->ops[3].u.block_id;
            emit_cmp_op(c, wreg(ins->ops[0].u.preg), &ins->ops[1], b8);
            p24_bra_blk(c, mcond_to_p24(mc), tgt);
            return;
        }

        case MI_AVR_CALL:
            p24_call_sym(c, ins->ops[0].u.sym.name);
            return;

        case MI_AVR_ICALL:
            p24_call_reg(c, wreg(ins->ops[0].u.preg));
            return;

        case MI_AVR_SWITCH_TBL: {
            uint32_t widx = wreg(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            if (jtid >= mf->jtables.len) return;
            const MJTable *jt = &mf->jtables.data[jtid];
            /* Unsigned bounds check: if widx >= num_entries (C=1 on PIC24), branch to default. */
            if (jt->num_entries <= 31u) {
                p24_cp_lit5(c, widx, jt->num_entries, false);
            } else {
                uint32_t t = pick_scratch(widx, 16u, 16u);
                p24_mov_imm(c, t, (uint16_t)jt->num_entries);
                p24_cp_rr(c, widx, t, false);
            }
            p24_bra_blk(c, P24_CC_C, jt->default_blk);
            /* PIC24 BRA Wn executes PC = PC + 2 + 2 * sext16(Wn) -> direct 1-word branch table! */
            p24_bra_reg(c, widx);
            for (uint32_t i = 0u; i < jt->num_entries; ++i) {
                p24_bra_blk(c, P24_CC_AL, jt->targets[i]);
            }
            return;
        }

        case MI_AVR_RET:
            p24_return(c);
            return;

        case MI_AVR_TRAP:
            p24_break(c);
            return;

        default:
            pir_asm_unexpected_op("pic24", ins->op);
            c->encode_err = true;
            return;
    }
}

/* =========================================================================
 * Block Tail Planning & Paired PUSH.D / POP.D Emission
 * ========================================================================= */

static void emit_block(Pic24Ctx *c, const MFunc *mf, uint32_t b, uint32_t next_b, uint32_t nb) {
    const MBlock *blk = &mf->blocks.data[b];
    uint32_t n = blk->insts.len;

    /* Find last two non-NOP instructions for fallthrough elimination / branch inversion */
    uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
    for (uint32_t j = n; j-- > 0u; ) {
        if (blk->insts.data[j].op == MI_NOP) continue;
        if (last_idx == UINT32_MAX) last_idx = j;
        else { prev_idx = j; break; }
    }
    bool skip_last = false, invert_br = false;
    uint32_t inv_tgt = 0u;
    if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_AVR_JMP) {
        uint32_t jtgt = redir_blk(c, blk->insts.data[last_idx].ops[0].u.block_id);
        if (next_b < nb && jtgt == redir_blk(c, next_b)) {
            skip_last = true;
        } else if (prev_idx != UINT32_MAX) {
            MOpcode pop = blk->insts.data[prev_idx].op;
            if (pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z || pop == MI_AVR_BR_CMP) {
                uint32_t bt_op = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
                uint32_t btgt = redir_blk(c, blk->insts.data[prev_idx].ops[bt_op].u.block_id);
                if (next_b < nb && btgt == redir_blk(c, next_b)) {
                    skip_last = true;
                    invert_br = true;
                    inv_tgt   = jtgt;
                }
            }
        }
    }

    for (uint32_t j = 0u; j < n && !c->encode_err; ++j) {
        if (skip_last && j == last_idx) continue;
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;

        /* Pair consecutive PUSH even, PUSH even+1 -> PUSH.D even */
        if (ins->op == MI_AVR_PUSH && (wreg(ins->ops[0].u.preg) & 1u) == 0u) {
            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k < n && blk->insts.data[k].op == MI_AVR_PUSH &&
                wreg(blk->insts.data[k].ops[0].u.preg) == wreg(ins->ops[0].u.preg) + 1u) {
                p24_push_d(c, wreg(ins->ops[0].u.preg));
                j = k;
                continue;
            }
        }
        /* Pair consecutive POP odd, POP odd-1 -> POP.D odd-1 */
        if (ins->op == MI_AVR_POP && (wreg(ins->ops[0].u.preg) & 1u) == 1u) {
            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k < n && blk->insts.data[k].op == MI_AVR_POP &&
                wreg(blk->insts.data[k].ops[0].u.preg) + 1u == wreg(ins->ops[0].u.preg)) {
                p24_pop_d(c, wreg(blk->insts.data[k].ops[0].u.preg));
                j = k;
                continue;
            }
        }

        bool inv = (invert_br && j == prev_idx);
        emit_mir_inst(c, mf, ins, inv, inv_tgt);
    }
}

/* =========================================================================
 * CodeEmitter Vtable Implementation
 * ========================================================================= */

static bool pic24_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Pic24Ctx *c = (Pic24Ctx *)em->ctx;
    (void)mod; (void)target;
    if (c->out) {
        fprintf(c->out, "\t; Generated by pirc for Microchip PIC24 (pic24-unknown-elf)\n");
        pir_asm_emit_dwarf_files(c->out, mod);
    }
    return true;
}

static bool pic24_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Pic24Ctx *c = (Pic24Ctx *)em->ctx;
    c->cur_fn_idx = mf->fn_index;
    c->local_seq  = 0u;
    c->fix_len    = 0u;
    c->encode_err = false;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    c->blk_redir = blk_redir;

    uint32_t nb = mf->blocks.len;
    if (c->out) {
        pir_asm_emit_func_prologue(c->out, mod, c->target, mf, 2u, "@", NULL);
        for (uint32_t b = 0u; b < nb; ++b) {
            if (blk_skip[b]) continue;
            if (b > 0u) fprintf(c->out, ".LBB%u_%u:\n", mf->fn_index, b);
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_skip[next_b]) next_b++;
            emit_block(c, mf, b, next_b, nb);
        }
        pir_asm_emit_func_epilogue(c->out, mod, c->target, mf, NULL);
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
        if (c->obj->secs[sec].len == 0u) c->obj->secs[sec].align = 4u;
        c->cur_sec = sec;
        pir_obj_sec_align(c->obj, sec, 4u);
        uint64_t fn_start = cur_pos(c);
        PirObjSymBind bind = (fn->linkage == PIR_LINK_INTERNAL) ? PIR_SYM_LOCAL
                           : (fn->linkage == PIR_LINK_WEAK)     ? PIR_SYM_WEAK
                                                                : PIR_SYM_GLOBAL;
        uint32_t fn_sym = pir_obj_define_sym(c->obj, fn->name, false, sec, fn_start, 0u, bind, PIR_SYM_FUNC);
        uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
        if (!blk_off) abort();

        for (uint32_t b = 0u; b < nb && !c->encode_err; ++b) {
            if (blk_skip[b]) continue;
            blk_off[b] = cur_pos(c);
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_skip[next_b]) next_b++;
            emit_block(c, mf, b, next_b, nb);
        }
        /* Resolve intra-function BRA displacements (1 instruction = 4 ELF bytes = 2 PC units). */
        for (uint32_t i = 0u; i < c->fix_len && !c->encode_err; ++i) {
            const P24Fixup *fx = &c->fixups[i];
            uint64_t tgt_off = (fx->kind == P24_FIX_BRA_LOCAL)
                               ? c->local_off[fx->target]
                               : blk_off[fx->target];
            int64_t disp = ((int64_t)tgt_off - (int64_t)(fx->pos + 4u)) / 4;
            if (disp < -32768 || disp > 32767) {
                c->encode_err = true;
                break;
            }
            uint8_t *p = c->obj->secs[sec].data + fx->pos;
            uint32_t iw = (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
                          ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
            iw = (iw & 0xFFFF0000u) | (uint32_t)(uint16_t)(int16_t)disp;
            p[0] = (uint8_t)(iw & 0xFFu);
            p[1] = (uint8_t)((iw >> 8u) & 0xFFu);
            p[2] = (uint8_t)((iw >> 16u) & 0xFFu);
            p[3] = 0u;
        }
        pir_obj_set_sym_size(c->obj, fn_sym, cur_pos(c) - fn_start);
        free(blk_off);
    }

    free(blk_redir);
    free(blk_skip);
    return !c->encode_err;
}

static bool pic24_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Pic24Ctx *c = (Pic24Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, NULL);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool pic24_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Pic24Ctx *c = (Pic24Ctx *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    free(c);
    em->ctx = NULL;
    return true;
}

static void pic24_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                      const PirTargetSpec *target) {
    Pic24Ctx *c = (Pic24Ctx *)calloc(1u, sizeof(Pic24Ctx));
    if (!c) abort();
    c->out    = out;
    c->obj    = obj;
    c->target = target;
    em->ctx                = c;
    em->emit_module_header = pic24_emit_header;
    em->emit_function      = pic24_emit_function;
    em->emit_globals       = pic24_emit_globals;
    em->emit_module_footer = pic24_emit_footer;
}

void pir_pic24_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    pic24_emitter_init_common(em, out, NULL, target);
}

void pir_pic24_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    pic24_emitter_init_common(em, NULL, obj, target);
}

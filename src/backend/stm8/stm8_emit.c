/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * STMicroelectronics STM8 (stm8-unknown-elf) Unified Assembly (-S) &
 * Direct Binary ELF32 (-c, EM_STM8 = 186, R_STM8_16 = 2) Emitter.
 *
 * Register file (STM8 Zero Page 0x00..0x25, Big-Endian):
 *   r0..r3  = 0x00..0x07 (caller-saved args/rets #0..#3)
 *   r4..r9  = 0x08..0x13 (callee-saved allocatable)
 *   r10     = 0x14..0x15 (caller-saved allocatable)
 *   r11..12 = 0x16..0x19 (caller-saved regalloc scratches GP0..GP1)
 *   r13     = 0x1A..0x1B (callee-saved regalloc scratch GP2)
 *   sp      = hardware 16-bit SP register
 *   fp      = 0x1C..0x1D (callee-saved frame pointer when use_fp)
 *   T0..T7  = 0x1E..0x25 (emitter internal byte temporaries)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/stm8/stm8_common.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R_STM8_16 2u

typedef enum {
    STM8_FIX_REL8_LOC = 0,
    STM8_FIX_REL8_BLK,
    STM8_FIX_ABS16_BLK,
    STM8_FIX_ABS16_JT
} Stm8FixKind;

typedef struct {
    Stm8FixKind kind;
    uint64_t    pos;
    uint32_t    target_id; /* local_id, block_id, or jtable_id */
} Stm8Fixup;

typedef struct {
    PirAsmBaseCtx        base; /* MUST be first: pir_backend_emit_asm casts em.ctx to PirAsmBaseCtx* */
    FILE                *out; /* non-NULL => text assembly mode */
    PirObj              *obj; /* non-NULL => direct ELF32 mode */
    const PirTargetSpec *target;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    uint64_t        fn_start;
    const uint32_t *blk_redir;
    const uint32_t *blk_est_off;
    uint32_t        cur_blk;
    bool            force_long_br;
    bool            emit_err;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    Stm8Fixup      *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    Stm8Cache       cache;
} Stm8Ctx;

static bool stm8_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "a", "x", "y", "sp", "cc", "xl", "xh", "yl", "yh"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static uint32_t redir_blk(const Stm8Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const Stm8Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static void eb(Stm8Ctx *c, uint8_t b) {
    if (c->obj) pir_obj_emit_u8(c->obj, c->cur_sec, b);
}

static void ew_be(Stm8Ctx *c, uint16_t w) {
    if (c->obj) {
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)((w >> 8u) & 0xFFu));
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(w & 0xFFu));
    }
}

static uint32_t new_local(Stm8Ctx *c) {
    uint32_t id = c->local_seq++;
    if (c->obj && id >= c->local_cap) {
        uint32_t nc = c->local_cap ? c->local_cap * 2u : 64u;
        while (nc <= id) nc *= 2u;
        uint64_t *nl = (uint64_t *)realloc(c->local_off, (size_t)nc * sizeof(uint64_t));
        if (!nl) abort();
        for (uint32_t i = c->local_cap; i < nc; ++i) nl[i] = UINT64_MAX;
        c->local_off = nl;
        c->local_cap = nc;
    }
    if (c->obj) c->local_off[id] = UINT64_MAX;
    return id;
}

static void def_local(Stm8Ctx *c, uint32_t id) {
    if (c->out) {
        fprintf(c->out, "%sl_%u:\n", pir_asm_lbl_pfx(c->target), id);
    } else {
        c->local_off[id] = cur_pos(c);
    }
}

static void add_fixup(Stm8Ctx *c, Stm8FixKind kind, uint64_t pos, uint32_t target_id) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        c->fix_cap = c->fix_cap ? (c->fix_cap * 2u) : 64u;
        c->fixups = (Stm8Fixup *)realloc(c->fixups, (size_t)c->fix_cap * sizeof(Stm8Fixup));
        if (!c->fixups) abort();
    }
    c->fixups[c->fix_len].kind      = kind;
    c->fixups[c->fix_len].pos       = pos;
    c->fixups[c->fix_len].target_id = target_id;
    c->fix_len++;
}

static bool stm8_can_short_br(const Stm8Ctx *c, uint32_t tgt_blk) {
    if (c->force_long_br || !c->blk_est_off) return false;
    uint32_t dist;
    if (tgt_blk > c->cur_blk) {
        dist = c->blk_est_off[tgt_blk] - c->blk_est_off[c->cur_blk];
    } else {
        dist = c->blk_est_off[c->cur_blk + 1u] - c->blk_est_off[tgt_blk];
    }
    return dist <= (c->out ? 116u : 122u);
}

static void emit_sym_off_asm(Stm8Ctx *c, const char *name, int64_t off) {
    pir_asm_emit_sym(c->out, c->target, name, NULL, stm8_needs_sym_quote);
    if (off > 0)      fprintf(c->out, "+%" PRId64, off);
    else if (off < 0) fprintf(c->out, "-%" PRId64, -off);
}

static void emit_sym_rel16(Stm8Ctx *c, const char *sym, int64_t off) {
    uint64_t pos = cur_pos(c);
    ew_be(c, 0u);
    uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, sym, false);
    pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_STM8_16, off);
}

/* =========================================================================
 * Low-Level Dual ASM / ELF32 Instruction Primitives
 * ========================================================================= */

static void op1(Stm8Ctx *c, const char *mn, uint8_t opc) {
    if (c->out) fprintf(c->out, "\t%s\n", mn);
    else eb(c, opc);
}

static void op_zp(Stm8Ctx *c, const char *fmt, uint8_t opc, uint8_t zp) {
    if (c->out) fprintf(c->out, fmt, (unsigned)zp);
    else { eb(c, opc); eb(c, zp); }
}

static void op_y_zp(Stm8Ctx *c, const char *fmt, uint8_t opc, uint8_t zp) {
    if (c->out) fprintf(c->out, fmt, (unsigned)zp);
    else { eb(c, 0x90u); eb(c, opc); eb(c, zp); }
}

static void op_imm8(Stm8Ctx *c, const char *fmt, uint8_t opc, uint8_t v) {
    if (c->out) fprintf(c->out, fmt, (unsigned)v);
    else { eb(c, opc); eb(c, v); }
}

static void op_imm16(Stm8Ctx *c, const char *fmt, uint8_t opc, uint16_t v) {
    if (c->out) fprintf(c->out, fmt, (unsigned)v);
    else { eb(c, opc); ew_be(c, v); }
}

static void op_aluw_zp(Stm8Ctx *c, const char *mn, uint8_t opc, uint8_t zp) {
    if (c->out) fprintf(c->out, "\t%s x, 0x00%02x\n", mn, (unsigned)zp);
    else { eb(c, 0x72u); eb(c, opc); eb(c, 0x00u); eb(c, zp); }
}

static void emit_mov_zp(Stm8Ctx *c, uint8_t dst_zp, uint8_t src_zp) {
    if (dst_zp == src_zp) return;
    if (c->out) fprintf(c->out, "\tmov 0x%02x, 0x%02x\n", (unsigned)dst_zp, (unsigned)src_zp);
    else { eb(c, 0x45u); eb(c, src_zp); eb(c, dst_zp); }
}

static void emit_mov_zp_imm(Stm8Ctx *c, uint8_t dst_zp, uint8_t imm8) {
    if (c->out) fprintf(c->out, "\tmov 0x%02x, #0x%02x\n", (unsigned)dst_zp, (unsigned)imm8);
    else { eb(c, 0x35u); eb(c, imm8); eb(c, 0x00u); eb(c, dst_zp); }
}

static void emit_jr_loc(Stm8Ctx *c, MCond cc, uint32_t lid) {
    if (c->out) {
        fprintf(c->out, "\t%s %sl_%u\n", stm8_jr_mnem(cc), pir_asm_lbl_pfx(c->target), lid);
    } else {
        eb(c, stm8_jr_opcode(cc));
        uint64_t p = cur_pos(c);
        eb(c, 0u);
        add_fixup(c, STM8_FIX_REL8_LOC, p, lid);
    }
}

static void emit_jra_loc(Stm8Ctx *c, uint32_t lid) {
    if (c->out) {
        fprintf(c->out, "\tjra %sl_%u\n", pir_asm_lbl_pfx(c->target), lid);
    } else {
        eb(c, 0x20u);
        uint64_t p = cur_pos(c);
        eb(c, 0u);
        add_fixup(c, STM8_FIX_REL8_LOC, p, lid);
    }
}

static void emit_jp_blk(Stm8Ctx *c, uint32_t dst_b) {
    if (c->out) {
        fprintf(c->out, "\tjp %sBB%u_%u\n", pir_asm_lbl_pfx(c->target), c->cur_fn_idx, dst_b);
    } else {
        eb(c, 0xCCu);
        uint64_t p = cur_pos(c);
        ew_be(c, 0u);
        add_fixup(c, STM8_FIX_ABS16_BLK, p, dst_b);
    }
}

static void emit_cond_br_blk(Stm8Ctx *c, MCond cc, uint32_t dst_b) {
    if (stm8_can_short_br(c, dst_b)) {
        if (c->out) {
            fprintf(c->out, "\t%s %sBB%u_%u\n", stm8_jr_mnem(cc),
                    pir_asm_lbl_pfx(c->target), c->cur_fn_idx, dst_b);
        } else {
            eb(c, stm8_jr_opcode(cc));
            uint64_t p = cur_pos(c);
            eb(c, 0u);
            add_fixup(c, STM8_FIX_REL8_BLK, p, dst_b);
        }
    } else {
        uint32_t skip = new_local(c);
        emit_jr_loc(c, pir_asm_invert_cond(cc), skip);
        emit_jp_blk(c, dst_b);
        def_local(c, skip);
    }
}

static void emit_x_indexed(Stm8Ctx *c, bool is_load, bool is_w16, uint16_t eff) {
    static const char *const F0[4]  = { "\tld (x), a\n",         "\tldw (x), y\n",
                                        "\tld a, (x)\n",         "\tldw x, (x)\n" };
    static const char *const F8[4]  = { "\tld (0x%02x, x), a\n", "\tldw (0x%02x, x), y\n",
                                        "\tld a, (0x%02x, x)\n", "\tldw x, (0x%02x, x)\n" };
    static const char *const F16[4] = { "\tld (0x%04x, x), a\n", "\tldw (0x%04x, x), y\n",
                                        "\tld a, (0x%04x, x)\n", "\tldw x, (0x%04x, x)\n" };
    static const uint8_t O0[4]  = { 0xF7u, 0xFFu, 0xF6u, 0xFEu };
    static const uint8_t O8[4]  = { 0xE7u, 0xEFu, 0xE6u, 0xEEu };
    static const uint8_t O16[4] = { 0xD7u, 0xDFu, 0xD6u, 0xDEu };
    uint32_t idx = (is_load ? 2u : 0u) | (is_w16 ? 1u : 0u);
    if (eff == 0u) {
        op1(c, F0[idx] + 1, O0[idx]);
    } else if (eff <= 255u) {
        op_imm8(c, F8[idx], O8[idx], (uint8_t)eff);
    } else {
        op_imm16(c, F16[idx], O16[idx], eff);
    }
}

static void emit_load_x(Stm8Ctx *c, MPReg r) {
    if (r == STM8_SP) {
        op1(c, "ldw x, sp", 0x96u);
        stm8_cache_kill_x(&c->cache);
        return;
    }
    if (c->cache.x_has_reg && c->cache.x_reg == r) return;
    uint32_t ridx = (uint32_t)r & 15u;
    if (c->cache.reg_imm_ok[ridx] && c->cache.x_has_imm &&
        c->cache.x_imm == c->cache.reg_imm[ridx]) {
        c->cache.x_has_reg = true;
        c->cache.x_reg     = r;
        return;
    }
    op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, stm8_zp_hi(r));
    stm8_cache_set_x(&c->cache, r);
}

static void emit_store_x(Stm8Ctx *c, MPReg r) {
    if (r == STM8_SP) {
        op1(c, "ldw sp, x", 0x94u);
        stm8_cache_kill_x(&c->cache);
        return;
    }
    op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, stm8_zp_hi(r));
    stm8_cache_kill_reg(&c->cache, r);
    stm8_cache_set_x(&c->cache, r);
}

static void emit_store_x_opt(Stm8Ctx *c, MPReg r, bool skip_zp) {
    if (skip_zp && r != STM8_SP) {
        stm8_cache_kill_reg(&c->cache, r);
        stm8_cache_set_x(&c->cache, r);
        return;
    }
    emit_store_x(c, r);
}

static void emit_sext_a_to_hi(Stm8Ctx *c, uint8_t d_hi) {
    uint32_t lpos = new_local(c);
    op_zp(c, "\tclr 0x%02x\n", 0x3Fu, d_hi);
    op1(c, "tnz a", 0x4Du);
    emit_jr_loc(c, MCOND_PL, lpos);
    op_zp(c, "\tdec 0x%02x\n", 0x3Au, d_hi);
    def_local(c, lpos);
}

static MCond emit_cmp(Stm8Ctx *c, uint8_t w, MPReg lhs, const MOperand *rhs, MCond cc) {
    if (w == 1u) {
        if (rhs->kind == MOP_IMM) {
            uint8_t imm8 = (uint8_t)(rhs->u.imm & 0xFF);
            if (imm8 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
                op_zp(c, "\ttnz 0x%02x\n", 0x3Du, stm8_zp_lo(lhs));
                if (cc == MCOND_LT) return MCOND_MI;
                if (cc == MCOND_GE) return MCOND_PL;
                return cc;
            }
            op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(lhs));
            op_imm8(c, "\tcp a, #0x%02x\n", 0xA1u, imm8);
            return cc;
        }
        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(lhs));
        op_zp(c, "\tcp a, 0x%02x\n", 0xB1u, stm8_zp_lo(rhs->u.preg));
        return cc;
    }

    emit_load_x(c, lhs);
    if (rhs->kind == MOP_IMM) {
        uint16_t imm16 = (uint16_t)rhs->u.imm;
        if (imm16 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
            op1(c, "tnzw x", 0x5Du);
            if (cc == MCOND_LT) return MCOND_MI;
            if (cc == MCOND_GE) return MCOND_PL;
            return cc;
        }
        op_imm16(c, "\tcpw x, #0x%04x\n", 0xA3u, imm16);
        return cc;
    }
    op_zp(c, "\tcpw x, 0x%02x\n", 0xB3u, stm8_zp_hi(rhs->u.preg));
    return cc;
}

static void emit_mul_byte_pair(Stm8Ctx *c, uint8_t zp_a, uint8_t zp_b) {
    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, zp_a);
    op1(c, "ld xl, a", 0x97u);
    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, zp_b);
    op1(c, "mul x, a", 0x42u);
}

static void emit_mul_wide_cross(Stm8Ctx *c, uint8_t zp_a, uint8_t zp_b) {
    emit_mul_byte_pair(c, zp_a, zp_b);
    op1(c, "ld a, xl", 0x9Fu);
    op_zp(c, "\tadd a, 0x%02x\n", 0xBBu, STM8_T2);
    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T2);
    op1(c, "ld a, xh", 0x9Eu);
    op_zp(c, "\tadc a, 0x%02x\n", 0xB9u, STM8_T1);
    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T1);
    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, STM8_T0);
    op_imm8(c, "\tadc a, #0x%02x\n", 0xA9u, 0u);
    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T0);
}

static void stm8_emit_inst(Stm8Ctx *c, const MFunc *mf, const MInst *ins,
                           bool invert_br, uint32_t inv_tgt) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint16_t v = (uint16_t)ins->ops[1].u.imm;
            if (ins->width == 1u) {
                uint8_t v8 = (uint8_t)(v & 0xFFu);
                if (v8 == 0u) op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_lo(d));
                else          emit_mov_zp_imm(c, stm8_zp_lo(d), v8);
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                if (!(c->cache.x_has_imm && c->cache.x_imm == v)) {
                    if (v == 0u) op1(c, "clrw x", 0x5Fu);
                    else         op_imm16(c, "\tldw x, #0x%04x\n", 0xAEu, v);
                }
                bool skip_zp = (ins->aux_id == 1u);
                emit_store_x_opt(c, d, skip_zp);
                if (skip_zp) {
                    c->cache.x_has_imm = true;
                    c->cache.x_imm     = v;
                } else {
                    stm8_cache_set_imm(&c->cache, d, v);
                }
            }
            return;
        }

        case MI_AVR_MOV:
        case MI_COPY: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d == s) return;
            if (ins->width == 1u) {
                emit_mov_zp(c, stm8_zp_lo(d), stm8_zp_lo(s));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                uint32_t sidx = (uint32_t)s & 15u;
                bool had_sym = (s != STM8_SP) && c->cache.reg_sym_ok[sidx];
                const char *sym = c->cache.reg_sym[sidx];
                int64_t soff = c->cache.reg_sym_off[sidx];
                bool had_imm = (s != STM8_SP) && c->cache.reg_imm_ok[sidx];
                uint16_t simm = c->cache.reg_imm[sidx];
                emit_load_x(c, s);
                emit_store_x(c, d);
                if (had_sym && d != STM8_SP) stm8_cache_set_sym(&c->cache, d, sym, soff);
                if (had_imm && d != STM8_SP) stm8_cache_set_imm(&c->cache, d, simm);
            }
            return;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off     = ins->ops[1].u.sym.offset;
            if (c->out) {
                fputs("\tldw x, #", c->out);
                emit_sym_off_asm(c, sym, off);
                fputc('\n', c->out);
            } else {
                eb(c, 0xAEu);
                emit_sym_rel16(c, sym, off);
            }
            emit_store_x(c, d);
            stm8_cache_set_sym(&c->cache, d, sym, off);
            return;
        }

        case MI_AVR_IN_SP:
            op1(c, "ldw x, sp", 0x96u);
            emit_store_x(c, ins->ops[0].u.preg);
            return;

        case MI_AVR_OUT_SP:
            emit_load_x(c, ins->ops[0].u.preg);
            op1(c, "ldw sp, x", 0x94u);
            return;

        case MI_AVR_ADJ_SP: {
            int64_t delta = ins->ops[0].u.imm;
            if (delta == 0) return;
            if (delta > 0 && delta <= 255) {
                op_imm8(c, "\taddw sp, #%u\n", 0x5Bu, (uint8_t)delta);
            } else if (delta < 0 && -delta <= 255) {
                op_imm8(c, "\tsubw sp, #%u\n", 0x52u, (uint8_t)(-delta));
            } else {
                op1(c, "ldw x, sp", 0x96u);
                op_imm16(c, "\taddw x, #0x%04x\n", 0x1Cu, (uint16_t)(int16_t)delta);
                op1(c, "ldw sp, x", 0x94u);
                stm8_cache_kill_x(&c->cache);
            }
            return;
        }

        case MI_AVR_PUSH:
            emit_load_x(c, ins->ops[0].u.preg);
            op1(c, "pushw x", 0x89u);
            return;

        case MI_AVR_POP:
            op1(c, "popw x", 0x85u);
            emit_store_x(c, ins->ops[0].u.preg);
            return;

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint8_t w = ins->width;
            uint32_t bidx = (uint32_t)b & 15u;

            if (b == STM8_SP && disp >= 0 && disp <= 255) {
                if (w == 1u) {
                    op_imm8(c, "\tld a, (0x%02x, sp)\n", 0x7Bu, (uint8_t)disp);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else {
                    op_imm8(c, "\tldw x, (0x%02x, sp)\n", 0x1Eu, (uint8_t)disp);
                    emit_store_x_opt(c, d, ins->aux_id == 1u);
                }
                return;
            }

            if (b != STM8_SP && c->cache.reg_sym_ok[bidx]) {
                const char *sym = c->cache.reg_sym[bidx];
                int64_t soff = c->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    if (c->out) {
                        fputs("\tld a, ", c->out);
                        emit_sym_off_asm(c, sym, soff);
                        fputc('\n', c->out);
                    } else {
                        eb(c, 0xC6u);
                        emit_sym_rel16(c, sym, soff);
                    }
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else {
                    if (c->out) {
                        fputs("\tldw x, ", c->out);
                        emit_sym_off_asm(c, sym, soff);
                        fputc('\n', c->out);
                    } else {
                        eb(c, 0xCEu);
                        emit_sym_rel16(c, sym, soff);
                    }
                    emit_store_x_opt(c, d, ins->aux_id == 1u);
                }
                return;
            }

            emit_load_x(c, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                op_imm16(c, "\taddw x, #0x%04x\n", 0x1Cu, (uint16_t)disp);
                stm8_cache_kill_x(&c->cache);
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                emit_x_indexed(c, true, false, eff);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                emit_x_indexed(c, true, true, eff);
                emit_store_x_opt(c, d, ins->aux_id == 1u);
            }
            return;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint8_t w = ins->width;
            uint32_t bidx = (uint32_t)b & 15u;

            if (b == STM8_SP && disp >= 0 && disp <= 255) {
                if (w == 1u) {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(s));
                    op_imm8(c, "\tld (0x%02x, sp), a\n", 0x6Bu, (uint8_t)disp);
                } else {
                    emit_load_x(c, s);
                    op_imm8(c, "\tldw (0x%02x, sp), x\n", 0x1Fu, (uint8_t)disp);
                }
                return;
            }

            if (b != STM8_SP && c->cache.reg_sym_ok[bidx]) {
                const char *sym = c->cache.reg_sym[bidx];
                int64_t soff = c->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(s));
                    if (c->out) {
                        fputs("\tld ", c->out);
                        emit_sym_off_asm(c, sym, soff);
                        fputs(", a\n", c->out);
                    } else {
                        eb(c, 0xC7u);
                        emit_sym_rel16(c, sym, soff);
                    }
                } else {
                    emit_load_x(c, s);
                    if (c->out) {
                        fputs("\tldw ", c->out);
                        emit_sym_off_asm(c, sym, soff);
                        fputs(", x\n", c->out);
                    } else {
                        eb(c, 0xCFu);
                        emit_sym_rel16(c, sym, soff);
                    }
                }
                return;
            }

            emit_load_x(c, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                op_imm16(c, "\taddw x, #0x%04x\n", 0x1Cu, (uint16_t)disp);
                stm8_cache_kill_x(&c->cache);
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(s));
                emit_x_indexed(c, false, false, eff);
            } else {
                op_y_zp(c, "\tldw y, 0x%02x\n", 0xBEu, stm8_zp_hi(s));
                emit_x_indexed(c, false, true, eff);
            }
            return;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                op_zp(c, "\tadd a, 0x%02x\n", 0xBBu, stm8_zp_lo(b));
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                if (c->cache.x_has_reg && c->cache.x_reg == b && a != b) {
                    MPReg tmp = a; a = b; b = tmp;
                }
                emit_load_x(c, a);
                op_aluw_zp(c, "addw", 0xBBu, stm8_zp_hi(b));
                emit_store_x(c, d);
            }
            return;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                op_zp(c, "\tsub a, 0x%02x\n", 0xB0u, stm8_zp_lo(b));
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                emit_load_x(c, a);
                op_aluw_zp(c, "subw", 0xB0u, stm8_zp_hi(b));
                emit_store_x(c, d);
            }
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                uint8_t v = (uint8_t)(imm & 0xFFu);
                if (v == 0u) {
                    if (d != a) {
                        emit_mov_zp(c, stm8_zp_lo(d), stm8_zp_lo(a));
                        stm8_cache_kill_reg(&c->cache, d);
                    }
                } else if (d == a && v == 1u) {
                    op_zp(c, "\tinc 0x%02x\n", 0x3Cu, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else if (d == a && v == 0xFFu) {
                    op_zp(c, "\tdec 0x%02x\n", 0x3Au, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                    op_imm8(c, "\tadd a, #0x%02x\n", 0xABu, v);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                }
            } else {
                uint32_t aidx = (uint32_t)a & 15u;
                bool had_sym = (a != STM8_SP) && c->cache.reg_sym_ok[aidx];
                const char *sym = c->cache.reg_sym[aidx];
                int64_t soff = c->cache.reg_sym_off[aidx] + (int64_t)(int16_t)imm;
                emit_load_x(c, a);
                if (imm == 1u)           { op1(c, "incw x", 0x5Cu); }
                else if (imm == 2u)      { op1(c, "incw x", 0x5Cu); op1(c, "incw x", 0x5Cu); }
                else if (imm == 0xFFFFu) { op1(c, "decw x", 0x5Au); }
                else if (imm == 0xFFFEu) { op1(c, "decw x", 0x5Au); op1(c, "decw x", 0x5Au); }
                else if (imm != 0u)      { op_imm16(c, "\taddw x, #0x%04x\n", 0x1Cu, imm); }
                emit_store_x(c, d);
                if (had_sym && d != STM8_SP) stm8_cache_set_sym(&c->cache, d, sym, soff);
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *fmt = (ins->op == MI_AVR_AND) ? "\tand a, 0x%02x\n"
                            : (ins->op == MI_AVR_OR)  ? "\tor a, 0x%02x\n" : "\txor a, 0x%02x\n";
            uint8_t opc = (ins->op == MI_AVR_AND) ? 0xB4u : (ins->op == MI_AVR_OR) ? 0xBAu : 0xB8u;
            op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
            op_zp(c, fmt, opc, stm8_zp_lo(b));
            op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
            if (ins->width >= 2u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_hi(a));
                op_zp(c, fmt, opc, stm8_zp_hi(b));
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_hi(d));
            }
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            uint8_t bytes[2] = { (uint8_t)(imm & 0xFFu), (uint8_t)((imm >> 8u) & 0xFFu) };
            uint8_t da[2]    = { stm8_zp_lo(d), stm8_zp_hi(d) };
            uint8_t aa[2]    = { stm8_zp_lo(a), stm8_zp_hi(a) };
            uint32_t nb      = (ins->width == 1u) ? 1u : 2u;
            for (uint32_t i = 0u; i < nb; ++i) {
                uint8_t m = bytes[i];
                if (ins->op == MI_AVR_ANDI) {
                    if (m == 0u)        op_zp(c, "\tclr 0x%02x\n", 0x3Fu, da[i]);
                    else if (m == 0xFFu) emit_mov_zp(c, da[i], aa[i]);
                    else {
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, aa[i]);
                        op_imm8(c, "\tand a, #0x%02x\n", 0xA4u, m);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, da[i]);
                    }
                } else if (ins->op == MI_AVR_ORI) {
                    if (m == 0u)        emit_mov_zp(c, da[i], aa[i]);
                    else if (m == 0xFFu) emit_mov_zp_imm(c, da[i], 0xFFu);
                    else {
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, aa[i]);
                        op_imm8(c, "\tor a, #0x%02x\n", 0xAAu, m);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, da[i]);
                    }
                } else {
                    if (m == 0u) emit_mov_zp(c, da[i], aa[i]);
                    else if (m == 0xFFu && d == a) op_zp(c, "\tcpl 0x%02x\n", 0x33u, da[i]);
                    else if (m == 0xFFu) {
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, aa[i]);
                        op1(c, "cpl a", 0x43u);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, da[i]);
                    } else {
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, aa[i]);
                        op_imm8(c, "\txor a, #0x%02x\n", 0xA8u, m);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, da[i]);
                    }
                }
            }
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            emit_mov_zp(c, stm8_zp_lo(d), stm8_zp_lo(s));
            op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_hi(d));
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(s));
            if (d != s) op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
            emit_sext_a_to_hi(c, stm8_zp_hi(d));
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                emit_mul_byte_pair(c, stm8_zp_lo(a), stm8_zp_lo(b));
                op1(c, "ld a, xl", 0x9Fu);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
            } else {
                emit_mul_byte_pair(c, stm8_zp_lo(a), stm8_zp_lo(b));
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
                emit_mul_byte_pair(c, stm8_zp_hi(a), stm8_zp_lo(b));
                op1(c, "ld a, xl", 0x9Fu);
                op_zp(c, "\tadd a, 0x%02x\n", 0xBBu, STM8_T0);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T0);
                emit_mul_byte_pair(c, stm8_zp_lo(a), stm8_zp_hi(b));
                op1(c, "ld a, xl", 0x9Fu);
                op_zp(c, "\tadd a, 0x%02x\n", 0xBBu, STM8_T0);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_hi(d));
                emit_mov_zp(c, stm8_zp_lo(d), STM8_T1);
            }
            stm8_cache_kill_x(&c->cache);
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg a   = ins->ops[2].u.preg, b   = ins->ops[3].u.preg;
            emit_load_x(c, a);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T4);
            emit_load_x(c, b);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T6);
            emit_mul_byte_pair(c, STM8_T5, STM8_T7);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T2);
            emit_mul_byte_pair(c, STM8_T4, STM8_T6);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
            emit_mul_wide_cross(c, STM8_T4, STM8_T7);
            emit_mul_wide_cross(c, STM8_T5, STM8_T6);
            if (ins->is_signed) {
                uint32_t l1 = new_local(c), l2 = new_local(c);
                op_zp(c, "\ttnz 0x%02x\n", 0x3Du, STM8_T4);
                emit_jr_loc(c, MCOND_PL, l1);
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
                op_aluw_zp(c, "subw", 0xB0u, STM8_T6);
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
                def_local(c, l1);
                op_zp(c, "\ttnz 0x%02x\n", 0x3Du, STM8_T6);
                emit_jr_loc(c, MCOND_PL, l2);
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
                op_aluw_zp(c, "subw", 0xB0u, STM8_T4);
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
                def_local(c, l2);
            }
            op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T2);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, stm8_zp_hi(dlo));
            op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, stm8_zp_hi(dhi));
            stm8_cache_kill_x(&c->cache);
            stm8_cache_kill_reg(&c->cache, dlo);
            stm8_cache_kill_reg(&c->cache, dhi);
            stm8_cache_set_x(&c->cache, dhi);
            return;
        }

        case MI_AVR_UDIV: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            bool is_rem = (ins->aux_id != 0u);
            if (ins->width == 1u) {
                op1(c, "clr a", 0x4Fu);
                op1(c, "ld xh, a", 0x95u);
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                op1(c, "ld xl, a", 0x97u);
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(b));
                op1(c, "div x, a", 0x62u);
                if (!is_rem) op1(c, "ld a, xl", 0x9Fu);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_x(&c->cache);
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                emit_load_x(c, a);
                op_y_zp(c, "\tldw y, 0x%02x\n", 0xBEu, stm8_zp_hi(b));
                op1(c, "divw x, y", 0x65u);
                if (is_rem) {
                    op_y_zp(c, "\tldw 0x%02x, y\n", 0xBFu, stm8_zp_hi(d));
                    stm8_cache_kill_x(&c->cache);
                    stm8_cache_kill_reg(&c->cache, d);
                } else {
                    emit_store_x(c, d);
                }
            }
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint8_t w = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            const char *mn8  = (ins->op == MI_AVR_SHLI) ? "sll a"  : (ins->op == MI_AVR_SHRI) ? "srl a"  : "sra a";
            const char *mn16 = (ins->op == MI_AVR_SHLI) ? "sllw x" : (ins->op == MI_AVR_SHRI) ? "srlw x" : "sraw x";
            uint8_t op8  = (ins->op == MI_AVR_SHLI) ? 0x48u : (ins->op == MI_AVR_SHRI) ? 0x44u : 0x47u;
            uint8_t op16 = (ins->op == MI_AVR_SHLI) ? 0x58u : (ins->op == MI_AVR_SHRI) ? 0x54u : 0x57u;
            if (w == 1u) {
                if (s == 0u) {
                    emit_mov_zp(c, stm8_zp_lo(d), stm8_zp_lo(a));
                } else if (s == 4u && ins->op != MI_AVR_SARI) {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                    op1(c, "swap a", 0x4Eu);
                    op_imm8(c, "\tand a, #0x%02x\n", 0xA4u, (ins->op == MI_AVR_SHLI) ? 0xF0u : 0x0Fu);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                } else {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                    for (uint32_t i = 0u; i < s; ++i) op1(c, mn8, op8);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                }
                stm8_cache_kill_reg(&c->cache, d);
                return;
            }
            if (s == 0u) {
                if (d != a) { emit_load_x(c, a); emit_store_x(c, d); }
                return;
            }
            if (s == 8u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_mov_zp(c, stm8_zp_hi(d), stm8_zp_lo(a));
                    op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_lo(d));
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_mov_zp(c, stm8_zp_lo(d), stm8_zp_hi(a));
                    op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_hi(d));
                } else {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_hi(a));
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                    emit_sext_a_to_hi(c, stm8_zp_hi(d));
                }
                stm8_cache_kill_reg(&c->cache, d);
                return;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SHLI) {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                    op1(c, "rrc a", 0x46u);
                    op1(c, "clr a", 0x4Fu);
                    op1(c, "rrc a", 0x46u);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_hi(d));
                    op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else if (ins->op == MI_AVR_SHRI) {
                    op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_hi(a));
                    op1(c, "sll a", 0x48u);
                    op1(c, "clr a", 0x4Fu);
                    op1(c, "rlc a", 0x49u);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                    op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&c->cache, d);
                } else {
                    uint32_t lpos = new_local(c);
                    op1(c, "clrw x", 0x5Fu);
                    op_zp(c, "\ttnz 0x%02x\n", 0x3Du, stm8_zp_hi(a));
                    emit_jr_loc(c, MCOND_PL, lpos);
                    op1(c, "decw x", 0x5Au);
                    def_local(c, lpos);
                    emit_store_x(c, d);
                }
                return;
            }
            if (s < 8u) {
                emit_load_x(c, a);
                for (uint32_t i = 0u; i < s; ++i) op1(c, mn16, op16);
                emit_store_x(c, d);
                return;
            }
            if (ins->op == MI_AVR_SHLI) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) op1(c, "sll a", 0x48u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_hi(d));
                op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_lo(d));
            } else if (ins->op == MI_AVR_SHRI) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) op1(c, "srl a", 0x44u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_hi(d));
            } else {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) op1(c, "sra a", 0x47u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                emit_sext_a_to_hi(c, stm8_zp_hi(d));
            }
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint32_t lloop = new_local(c), ldone = new_local(c);
            if (ins->width == 1u) {
                const char *mn8 = (ins->op == MI_AVR_SHL) ? "sll a" : (ins->op == MI_AVR_SHR) ? "srl a" : "sra a";
                uint8_t op8 = (ins->op == MI_AVR_SHL) ? 0x48u : (ins->op == MI_AVR_SHR) ? 0x44u : 0x47u;
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(b));
                op_imm8(c, "\tand a, #0x%02x\n", 0xA4u, 7u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T0);
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(a));
                op_zp(c, "\ttnz 0x%02x\n", 0x3Du, STM8_T0);
                emit_jr_loc(c, MCOND_EQ, ldone);
                def_local(c, lloop);
                op1(c, mn8, op8);
                op_zp(c, "\tdec 0x%02x\n", 0x3Au, STM8_T0);
                emit_jr_loc(c, MCOND_NE, lloop);
                def_local(c, ldone);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                const char *mn16 = (ins->op == MI_AVR_SHL) ? "sllw x" : (ins->op == MI_AVR_SHR) ? "srlw x" : "sraw x";
                uint8_t op16 = (ins->op == MI_AVR_SHL) ? 0x58u : (ins->op == MI_AVR_SHR) ? 0x54u : 0x57u;
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(b));
                op_imm8(c, "\tand a, #0x%02x\n", 0xA4u, 15u);
                emit_load_x(c, a);
                op1(c, "tnz a", 0x4Du);
                emit_jr_loc(c, MCOND_EQ, ldone);
                def_local(c, lloop);
                op1(c, mn16, op16);
                op1(c, "dec a", 0x4Au);
                emit_jr_loc(c, MCOND_NE, lloop);
                def_local(c, ldone);
                emit_store_x(c, d);
            }
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MCond orig_cc = ins->ops[3].u.cond;
            bool no_alias = (d != lhs) &&
                            (ins->ops[2].kind == MOP_IMM || d != ins->ops[2].u.preg);
            if (orig_cc != MCOND_CC && orig_cc != MCOND_CS && no_alias) {
                uint32_t lskip = new_local(c);
                op_zp(c, "\tclr 0x%02x\n", 0x3Fu, stm8_zp_lo(d));
                MCond cc = emit_cmp(c, ins->width, lhs, &ins->ops[2], orig_cc);
                emit_jr_loc(c, pir_asm_invert_cond(cc), lskip);
                op_zp(c, "\tinc 0x%02x\n", 0x3Cu, stm8_zp_lo(d));
                def_local(c, lskip);
            } else {
                MCond cc = emit_cmp(c, ins->width, lhs, &ins->ops[2], orig_cc);
                if (cc == MCOND_CC) {
                    op1(c, "clr a", 0x4Fu);
                    op1(c, "rlc a", 0x49u);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                } else if (cc == MCOND_CS) {
                    op1(c, "ccf", 0x8Cu);
                    op1(c, "clr a", 0x4Fu);
                    op1(c, "rlc a", 0x49u);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                } else {
                    uint32_t ltrue = new_local(c), ldone = new_local(c);
                    emit_jr_loc(c, cc, ltrue);
                    op1(c, "clr a", 0x4Fu);
                    emit_jra_loc(c, ldone);
                    def_local(c, ltrue);
                    op_imm8(c, "\tld a, #0x%02x\n", 0xA6u, 1u);
                    def_local(c, ldone);
                    op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                }
            }
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            uint32_t lf = new_local(c), ld = new_local(c);
            op_zp(c, "\ttnz 0x%02x\n", 0x3Du, stm8_zp_lo(cond));
            emit_jr_loc(c, MCOND_EQ, lf);
            if (ins->width == 1u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(tv));
                emit_jra_loc(c, ld);
                def_local(c, lf);
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(fv));
                def_local(c, ld);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, stm8_zp_hi(tv));
                emit_jra_loc(c, ld);
                def_local(c, lf);
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, stm8_zp_hi(fv));
                def_local(c, ld);
                emit_store_x(c, d);
            }
            return;
        }

        case MI_AVR_JMP: {
            uint32_t dst_b = redir_blk(c, ins->ops[0].u.block_id);
            if (stm8_can_short_br(c, dst_b)) {
                if (c->out) {
                    fprintf(c->out, "\tjra %sBB%u_%u\n",
                            pir_asm_lbl_pfx(c->target), c->cur_fn_idx, dst_b);
                } else {
                    eb(c, 0x20u);
                    uint64_t p = cur_pos(c);
                    eb(c, 0u);
                    add_fixup(c, STM8_FIX_REL8_BLK, p, dst_b);
                }
            } else {
                emit_jp_blk(c, dst_b);
            }
            stm8_cache_reset(&c->cache);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t dst_b = invert_br ? inv_tgt : redir_blk(c, ins->ops[1].u.block_id);
            MCond cc = (ins->op == MI_AVR_BR_NZ) ? MCOND_NE : MCOND_EQ;
            if (invert_br) cc = pir_asm_invert_cond(cc);
            if (ins->width == 1u) {
                op_zp(c, "\ttnz 0x%02x\n", 0x3Du, stm8_zp_lo(r));
            } else {
                emit_load_x(c, r);
                op1(c, "tnzw x", 0x5Du);
            }
            emit_cond_br_blk(c, cc, dst_b);
            return;
        }

        case MI_AVR_BR_CMP: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc  = ins->ops[2].u.cond;
            uint32_t dst_b = invert_br ? inv_tgt : redir_blk(c, ins->ops[3].u.block_id);
            if (invert_br) cc = pir_asm_invert_cond(cc);
            cc = emit_cmp(c, ins->width, lhs, &ins->ops[1], cc);
            emit_cond_br_blk(c, cc, dst_b);
            return;
        }

        case MI_AVR_CALL: {
            const char *sym = ins->ops[0].u.sym.name;
            if (c->out) {
                fputs("\tcall ", c->out);
                pir_asm_emit_sym(c->out, c->target, sym, NULL, stm8_needs_sym_quote);
                fputc('\n', c->out);
            } else {
                eb(c, 0xCDu);
                emit_sym_rel16(c, sym, 0);
            }
            stm8_cache_reset(&c->cache);
            return;
        }

        case MI_AVR_ICALL:
            emit_load_x(c, ins->ops[0].u.preg);
            op1(c, "call (x)", 0xFDu);
            stm8_cache_reset(&c->cache);
            return;

        case MI_AVR_SWITCH_TBL: {
            MPReg idx_r   = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(c, jt->default_blk);
            uint32_t lgo   = new_local(c);
            emit_load_x(c, idx_r);
            op_imm16(c, "\tcpw x, #0x%04x\n", 0xA3u, (uint16_t)jt->num_entries);
            emit_jr_loc(c, MCOND_CC, lgo);
            emit_jp_blk(c, def_b);
            def_local(c, lgo);
            op1(c, "sllw x", 0x58u);
            if (c->out) {
                fprintf(c->out, "\tldw x, (%sJT_%u_%u, x)\n",
                        pir_asm_lbl_pfx(c->target), c->cur_fn_idx, jtid);
            } else {
                eb(c, 0xDEu);
                uint64_t jp = cur_pos(c);
                ew_be(c, 0u);
                add_fixup(c, STM8_FIX_ABS16_JT, jp, jtid);
            }
            op1(c, "jp (x)", 0xFCu);
            stm8_cache_reset(&c->cache);
            return;
        }

        case MI_AVR_RET:
            op1(c, "ret", 0x81u);
            stm8_cache_reset(&c->cache);
            return;

        case MI_AVR_TRAP:
            if (c->out) {
                fputs("\tcall __pir_stm8_trap\n", c->out);
            } else {
                eb(c, 0xCDu);
                emit_sym_rel16(c, "__pir_stm8_trap", 0);
            }
            stm8_cache_reset(&c->cache);
            return;

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            op1(c, "push cc", 0x8Au);
            op1(c, "sim", 0x9Bu);
            emit_load_x(c, p);
            if (ins->width == 1u) {
                op1(c, "ld a, (x)", 0xF6u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d));
                stm8_cache_kill_reg(&c->cache, d);
            } else {
                op1(c, "ldw x, (x)", 0xFEu);
                emit_store_x(c, d);
            }
            op1(c, "pop cc", 0x86u);
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg s = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            op1(c, "push cc", 0x8Au);
            op1(c, "sim", 0x9Bu);
            emit_load_x(c, p);
            if (ins->width == 1u) {
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(s));
                op1(c, "ld (x), a", 0xF7u);
            } else {
                op_y_zp(c, "\tldw y, 0x%02x\n", 0xBEu, stm8_zp_hi(s));
                op1(c, "ldw (x), y", 0xFFu);
            }
            op1(c, "pop cc", 0x86u);
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            op1(c, "push cc", 0x8Au);
            op1(c, "sim", 0x9Bu);
            emit_load_x(c, p);
            op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
            if (ins->width == 1u) {
                op1(c, "ld a, (x)", 0xF6u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T3);
                switch (rop) {
                    case PIR_RMW_XCHG: op_zp(c, "\tld a, 0x%02x\n",  0xB6u, stm8_zp_lo(v)); break;
                    case PIR_RMW_ADD:  op_zp(c, "\tadd a, 0x%02x\n", 0xBBu, stm8_zp_lo(v)); break;
                    case PIR_RMW_SUB:  op_zp(c, "\tsub a, 0x%02x\n", 0xB0u, stm8_zp_lo(v)); break;
                    case PIR_RMW_AND:  op_zp(c, "\tand a, 0x%02x\n", 0xB4u, stm8_zp_lo(v)); break;
                    case PIR_RMW_OR:   op_zp(c, "\tor a, 0x%02x\n",  0xBAu, stm8_zp_lo(v)); break;
                    case PIR_RMW_XOR:  op_zp(c, "\txor a, 0x%02x\n", 0xB8u, stm8_zp_lo(v)); break;
                    case PIR_RMW_NAND:
                        op_zp(c, "\tand a, 0x%02x\n", 0xB4u, stm8_zp_lo(v));
                        op1(c, "cpl a", 0x43u);
                        break;
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        uint32_t lk = new_local(c);
                        op_zp(c, "\tcp a, 0x%02x\n", 0xB1u, stm8_zp_lo(v));
                        emit_jr_loc(c, keep, lk);
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(v));
                        def_local(c, lk);
                        break;
                    }
                }
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
                op1(c, "ld (x), a", 0xF7u);
                emit_mov_zp(c, stm8_zp_lo(d), STM8_T3);
                op1(c, "pop cc", 0x86u);
            } else {
                op1(c, "ldw x, (x)", 0xFEu);
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T2);
                switch (rop) {
                    case PIR_RMW_XCHG: op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, stm8_zp_hi(v)); break;
                    case PIR_RMW_ADD:  op_aluw_zp(c, "addw", 0xBBu, stm8_zp_hi(v)); break;
                    case PIR_RMW_SUB:  op_aluw_zp(c, "subw", 0xB0u, stm8_zp_hi(v)); break;
                    case PIR_RMW_AND:
                    case PIR_RMW_OR:
                    case PIR_RMW_XOR:
                    case PIR_RMW_NAND: {
                        const char *fmt = (rop == PIR_RMW_OR)  ? "\tor a, 0x%02x\n"
                                        : (rop == PIR_RMW_XOR) ? "\txor a, 0x%02x\n" : "\tand a, 0x%02x\n";
                        uint8_t opc = (rop == PIR_RMW_OR) ? 0xBAu : (rop == PIR_RMW_XOR) ? 0xB8u : 0xB4u;
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, STM8_T3);
                        op_zp(c, fmt, opc, stm8_zp_lo(v));
                        if (rop == PIR_RMW_NAND) op1(c, "cpl a", 0x43u);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T5);
                        op_zp(c, "\tld a, 0x%02x\n", 0xB6u, STM8_T2);
                        op_zp(c, fmt, opc, stm8_zp_hi(v));
                        if (rop == PIR_RMW_NAND) op1(c, "cpl a", 0x43u);
                        op_zp(c, "\tld 0x%02x, a\n", 0xB7u, STM8_T4);
                        op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T4);
                        break;
                    }
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        uint32_t lk = new_local(c);
                        op_zp(c, "\tcpw x, 0x%02x\n", 0xB3u, stm8_zp_hi(v));
                        emit_jr_loc(c, keep, lk);
                        op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, stm8_zp_hi(v));
                        def_local(c, lk);
                        break;
                    }
                }
                if (c->out) fputs("\tldw y, x\n", c->out);
                else { eb(c, 0x90u); eb(c, 0x93u); }
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
                op1(c, "ldw (x), y", 0xFFu);
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T2);
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, stm8_zp_hi(d));
                op1(c, "pop cc", 0x86u);
            }
            stm8_cache_kill_x(&c->cache);
            stm8_cache_kill_reg(&c->cache, d);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t lf = new_local(c), ld = new_local(c);
            op1(c, "push cc", 0x8Au);
            op1(c, "sim", 0x9Bu);
            emit_load_x(c, p);
            if (ins->width == 1u) {
                op1(c, "ld a, (x)", 0xF6u);
                op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d_old));
                op_zp(c, "\tcp a, 0x%02x\n", 0xB1u, stm8_zp_lo(exp));
                emit_jr_loc(c, MCOND_NE, lf);
                op_zp(c, "\tld a, 0x%02x\n", 0xB6u, stm8_zp_lo(des));
                op1(c, "ld (x), a", 0xF7u);
            } else {
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, STM8_T0);
                op1(c, "ldw x, (x)", 0xFEu);
                op_zp(c, "\tldw 0x%02x, x\n", 0xBFu, stm8_zp_hi(d_old));
                op_zp(c, "\tcpw x, 0x%02x\n", 0xB3u, stm8_zp_hi(exp));
                emit_jr_loc(c, MCOND_NE, lf);
                op_zp(c, "\tldw x, 0x%02x\n", 0xBEu, STM8_T0);
                op_y_zp(c, "\tldw y, 0x%02x\n", 0xBEu, stm8_zp_hi(des));
                op1(c, "ldw (x), y", 0xFFu);
            }
            op_imm8(c, "\tld a, #0x%02x\n", 0xA6u, 1u);
            emit_jra_loc(c, ld);
            def_local(c, lf);
            op1(c, "clr a", 0x4Fu);
            def_local(c, ld);
            op_zp(c, "\tld 0x%02x, a\n", 0xB7u, stm8_zp_lo(d_ok));
            op1(c, "pop cc", 0x86u);
            stm8_cache_kill_x(&c->cache);
            stm8_cache_kill_reg(&c->cache, d_old);
            stm8_cache_kill_reg(&c->cache, d_ok);
            return;
        }

        default:
            pir_asm_unexpected_op("stm8", ins->op);
            c->emit_err = true;
            return;
    }
}

/* =========================================================================
 * CodeEmitter Vtable (Unified Text Assembly & Direct ELF32 Binary)
 * ========================================================================= */

static bool stm8_emit_blocks_pass(Stm8Ctx *c, const PirModule *mod, const MFunc *mf,
                                  const bool *blk_skip, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    const char *lp = c->out ? pir_asm_lbl_pfx(c->target) : NULL;
    PirDwarfLocState dloc = {0};

    for (uint32_t b = 0u; b < nb && !c->emit_err; ++b) {
        if (actual_blk_off) actual_blk_off[b] = cur_pos(c);
        if (blk_skip && blk_skip[b]) continue;
        c->cur_blk = b;
        stm8_cache_reset(&c->cache);
        if (c->out && b > 0u) fprintf(c->out, "%sBB%u_%u:\n", lp, mf->fn_index, b);

        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip && blk_skip[next_b]) next_b++;
        const MBlock *blk = &mf->blocks.data[b];
        PirAsmTailPlan tp = pir_asm_plan_block_tail(blk, c->blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len && !c->emit_err; ++j) {
            if (tp.skip_last_jmp && j == tp.last_idx) continue;
            const MInst *ins = &blk->insts.data[j];
            if (c->out && ins->op != MI_NOP) {
                pir_asm_emit_dwarf_loc(c->out, mod, mf->pir_fn, &dloc, ins->loc_idx);
            }
            bool inv = (tp.invert_br && j == tp.prev_idx);
#ifdef PIR_VERIFY_ALL
            uint64_t before = cur_pos(c);
#endif
            stm8_emit_inst(c, mf, ins, inv, tp.inv_tgt_blk);
#ifdef PIR_VERIFY_ALL
            if (c->obj && !c->emit_err && !c->force_long_br) {
                uint64_t enc_bytes = cur_pos(c) - before;
                uint32_t est_bytes = stm8_est_inst_bytes(ins);
                if (enc_bytes > (uint64_t)est_bytes) {
                    fprintf(stderr, "INTERNAL ERROR: stm8_est_inst_bytes undercount: op=%u actual=%llu est=%u\n",
                            (unsigned)ins->op, (unsigned long long)enc_bytes, (unsigned)est_bytes);
                    abort();
                }
            }
#endif
        }
    }
    if (actual_blk_off) actual_blk_off[nb] = cur_pos(c);
    return !c->emit_err;
}

static bool stm8_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8Ctx *c = (Stm8Ctx *)em->ctx;
    (void)target;
    if (c->out) {
        fputs("; Generated by pirc for STMicroelectronics STM8 (stm8-unknown-elf)\n", c->out);
        pir_asm_emit_dwarf_files(c->out, mod);
    }
    return true;
}

static bool stm8_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Stm8Ctx *c            = (Stm8Ctx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb           = mf->blocks.len;

    c->cur_fn_idx = mf->fn_index;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    c->blk_redir = blk_redir;

    uint32_t *blk_est_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_est_off) abort();
    uint32_t est_cur = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_est_off[b] = est_cur;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_cur += stm8_est_inst_bytes(&blk->insts.data[j]);
        }
    }
    blk_est_off[nb] = est_cur;
    c->blk_est_off  = blk_est_off;

    bool ok = true;
    if (c->out) {
        const char *lp = pir_asm_lbl_pfx(c->target);
        pir_asm_emit_func_prologue(c->out, mod, c->target, mf, 0u, "@", stm8_needs_sym_quote);
        c->emit_err      = false;
        c->force_long_br = false;
        ok = stm8_emit_blocks_pass(c, mod, mf, blk_skip, NULL);
        for (uint32_t t = 0u; t < mf->jtables.len; ++t) {
            const MJTable *jt = &mf->jtables.data[t];
            fprintf(c->out, "%sJT_%u_%u:\n", lp, mf->fn_index, t);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(c->out, "\t.word %sBB%u_%u\n", lp, mf->fn_index, redir_blk(c, jt->targets[e]));
            }
        }
        pir_asm_emit_func_epilogue(c->out, mod, c->target, mf, stm8_needs_sym_quote);
    } else {
        c->cur_sec = pir_obj_begin_func_section(c->obj, fn, true, 1u);
        if (c->obj->secs[c->cur_sec].len == 0u) {
            c->obj->secs[c->cur_sec].align = 1u;
        }
        uint64_t fn_start         = cur_pos(c);
        c->fn_start               = fn_start;
        uint32_t fn_sym           = pir_obj_define_sym(c->obj, fn->name, false, c->cur_sec,
                                                       fn_start, 0u,
                                                       pir_obj_bind_from_linkage(fn->linkage),
                                                       PIR_SYM_FUNC);
        uint32_t sec_start_relocs = c->obj->secs[c->cur_sec].reloc_len;

        uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
        uint64_t *jt_off         = mf->jtables.len ? (uint64_t *)calloc(mf->jtables.len, sizeof(uint64_t)) : NULL;
        if (!actual_blk_off || (mf->jtables.len && !jt_off)) abort();

        ok = false;
        for (uint32_t rlvl = 0u; rlvl < 3u; ++rlvl) {
            c->obj->secs[c->cur_sec].len       = fn_start;
            c->obj->secs[c->cur_sec].reloc_len = sec_start_relocs;
            c->fix_len       = 0u;
            c->local_seq     = 0u;
            c->emit_err      = false;
            c->force_long_br = (rlvl == 2u);
            memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

            if (!stm8_emit_blocks_pass(c, mod, mf, blk_skip, actual_blk_off)) {
                ok = false;
                break;
            }

            for (uint32_t t = 0u; t < mf->jtables.len; ++t) {
                jt_off[t] = cur_pos(c);
                const MJTable *jt = &mf->jtables.data[t];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    uint64_t ep = cur_pos(c);
                    ew_be(c, 0u);
                    add_fixup(c, STM8_FIX_ABS16_BLK, ep, redir_blk(c, jt->targets[e]));
                }
            }

            bool rel8_overflow = false;
            bool need_anchor   = false;
            for (uint32_t fi = 0u; fi < c->fix_len; ++fi) {
                const Stm8Fixup *fx = &c->fixups[fi];
                if (fx->kind == STM8_FIX_REL8_LOC || fx->kind == STM8_FIX_REL8_BLK) {
                    uint64_t dst = (fx->kind == STM8_FIX_REL8_LOC)
                                   ? c->local_off[fx->target_id]
                                   : actual_blk_off[fx->target_id];
                    int64_t rel  = (int64_t)dst - (int64_t)(fx->pos + 1u);
                    if (rel < -128 || rel > 127) {
                        rel8_overflow = true;
                        break;
                    }
                    c->obj->secs[c->cur_sec].data[fx->pos] = (uint8_t)(int8_t)rel;
                } else {
                    need_anchor = true;
                }
            }
            if (rel8_overflow) continue;

            if (rlvl == 0u && need_anchor && nb > 1u) {
                for (uint32_t b = 0u; b <= nb; ++b) {
                    blk_est_off[b] = (uint32_t)(actual_blk_off[b] - fn_start);
                }
                continue;
            }

            if (need_anchor) {
                char aname[64];
                snprintf(aname, sizeof(aname), ".Lfn%u", c->cur_fn_idx);
                uint32_t anchor = pir_obj_define_sym(c->obj, aname, true, c->cur_sec,
                                                     fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                for (uint32_t fi = 0u; fi < c->fix_len; ++fi) {
                    const Stm8Fixup *fx = &c->fixups[fi];
                    if (fx->kind == STM8_FIX_ABS16_BLK) {
                        int64_t add = (int64_t)(actual_blk_off[fx->target_id] - fn_start);
                        pir_obj_add_elf_reloc(c->obj, c->cur_sec, fx->pos, anchor, R_STM8_16, add);
                    } else if (fx->kind == STM8_FIX_ABS16_JT) {
                        int64_t add = (int64_t)(jt_off[fx->target_id] - fn_start);
                        pir_obj_add_elf_reloc(c->obj, c->cur_sec, fx->pos, anchor, R_STM8_16, add);
                    }
                }
            }

            ok = true;
            break;
        }

        pir_obj_set_sym_size(c->obj, fn_sym, cur_pos(c) - fn_start);
        free(jt_off);
        free(actual_blk_off);
    }

    c->blk_redir   = NULL;
    c->blk_est_off = NULL;
    free(blk_est_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool stm8_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8Ctx *c = (Stm8Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, stm8_needs_sym_quote);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool stm8_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8Ctx *c = (Stm8Ctx *)em->ctx;
    bool ok = c->out ? pir_asm_emit_module_footer(c->out, mod, target) : true;
    free(c->local_off);
    free(c->fixups);
    c->local_off = NULL;
    c->fixups    = NULL;
    return ok;
}

static void stm8_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                     const PirTargetSpec *target) {
    Stm8Ctx *c = (Stm8Ctx *)calloc(1u, sizeof(Stm8Ctx));
    if (!c) abort();
    c->out                 = out;
    c->obj                 = obj;
    c->target              = target;
    em->ctx                = c;
    em->emit_module_header = stm8_emit_header;
    em->emit_function      = stm8_emit_func;
    em->emit_globals       = stm8_emit_globals;
    em->emit_module_footer = stm8_emit_footer;
}

void pir_stm8_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    stm8_emitter_init_common(em, out, NULL, target);
}

void pir_stm8_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    stm8_emitter_init_common(em, NULL, obj, target);
}

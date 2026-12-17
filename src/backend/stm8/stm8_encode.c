/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * STMicroelectronics STM8 (stm8-unknown-elf) Direct Binary ELF32 Emitter.
 *
 * Emits STM8 big-endian machine code directly into PirObj (EM_STM8 = 186) with
 * R_STM8_16 (type 2) relocations and per-function .text.<name> sections so
 * pirld --gc-sections eliminates unused runtime/soft-float helpers.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/stm8/stm8_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R_STM8_16 2u

typedef enum {
    STM8_FIX_REL8_BLK = 0,
    STM8_FIX_ABS16_BLK,
    STM8_FIX_ABS16_JT
} Stm8FixKind;

typedef struct {
    Stm8FixKind kind;
    uint64_t    pos;
    uint32_t    target_id; /* block_id or jtable_id */
} Stm8Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint64_t             fn_start;
    const uint32_t      *blk_redir;
    const uint32_t      *blk_est_off;
    uint32_t             cur_blk;
    bool                 force_long_br;
    bool                 encode_err;
    Stm8Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    Stm8Cache            cache;
} Stm8EncCtx;

static inline uint64_t cur_pos(const Stm8EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static inline void emit_u8(Stm8EncCtx *ctx, uint8_t b) {
    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, b);
}

static inline void emit_u16_be(Stm8EncCtx *ctx, uint16_t w) {
    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, (uint8_t)((w >> 8u) & 0xFFu));
    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, (uint8_t)(w & 0xFFu));
}

static inline void patch_u8(Stm8EncCtx *ctx, uint64_t pos, uint8_t b) {
    ctx->obj->secs[ctx->cur_sec].data[pos] = b;
}

static void add_fixup(Stm8EncCtx *ctx, Stm8FixKind kind, uint64_t pos, uint32_t target_id) {
    if (ctx->fix_len == ctx->fix_cap) {
        ctx->fix_cap = ctx->fix_cap ? (ctx->fix_cap * 2u) : 64u;
        ctx->fixups = (Stm8Fixup *)realloc(ctx->fixups, (size_t)ctx->fix_cap * sizeof(Stm8Fixup));
        if (!ctx->fixups) abort();
    }
    ctx->fixups[ctx->fix_len].kind      = kind;
    ctx->fixups[ctx->fix_len].pos       = pos;
    ctx->fixups[ctx->fix_len].target_id = target_id;
    ctx->fix_len++;
}

static void emit_sym_rel16(Stm8EncCtx *ctx, const char *sym, int64_t off) {
    uint64_t pos = cur_pos(ctx);
    emit_u16_be(ctx, 0u);
    uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, sym, false);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym_idx, R_STM8_16, off);
}

static uint32_t redir_blk(const Stm8EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static bool stm8_can_short_br(const Stm8EncCtx *ctx, uint32_t tgt_blk) {
    if (ctx->force_long_br || !ctx->blk_est_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_est_off[tgt_blk] - ctx->blk_est_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_est_off[ctx->cur_blk + 1u] - ctx->blk_est_off[tgt_blk];
    }
    return dist <= 122u;
}

static PirObjSymBind stm8_bind(PirLinkage l) {
    if (l == PIR_LINK_EXPORT) return PIR_SYM_GLOBAL;
    if (l == PIR_LINK_WEAK)   return PIR_SYM_WEAK;
    return PIR_SYM_LOCAL;
}

static void emit_load_x(Stm8EncCtx *ctx, MPReg r) {
    if (r == STM8_SP) {
        emit_u8(ctx, 0x96u); /* ldw x, sp */
        stm8_cache_kill_x(&ctx->cache);
        return;
    }
    if (ctx->cache.x_has_reg && ctx->cache.x_reg == r) return;
    uint32_t ridx = (uint32_t)r & 15u;
    if (ctx->cache.reg_imm_ok[ridx] && ctx->cache.x_has_imm &&
        ctx->cache.x_imm == ctx->cache.reg_imm[ridx]) {
        ctx->cache.x_has_reg = true;
        ctx->cache.x_reg     = r;
        return;
    }
    emit_u8(ctx, 0xBEu);
    emit_u8(ctx, stm8_zp_hi(r));
    stm8_cache_set_x(&ctx->cache, r);
}

static void emit_store_x(Stm8EncCtx *ctx, MPReg r) {
    if (r == STM8_SP) {
        emit_u8(ctx, 0x94u); /* ldw sp, x */
        stm8_cache_kill_x(&ctx->cache);
        return;
    }
    emit_u8(ctx, 0xBFu);
    emit_u8(ctx, stm8_zp_hi(r));
    stm8_cache_kill_reg(&ctx->cache, r);
    stm8_cache_set_x(&ctx->cache, r);
}

static void emit_store_x_opt(Stm8EncCtx *ctx, MPReg r, bool skip_zp) {
    if (skip_zp && r != STM8_SP) {
        stm8_cache_kill_reg(&ctx->cache, r);
        stm8_cache_set_x(&ctx->cache, r);
        return;
    }
    emit_store_x(ctx, r);
}

static void emit_mov_zp(Stm8EncCtx *ctx, uint8_t dst_zp, uint8_t src_zp) {
    if (dst_zp == src_zp) return;
    /* MOV dst, src -> 45 src dst */
    emit_u8(ctx, 0x45u);
    emit_u8(ctx, src_zp);
    emit_u8(ctx, dst_zp);
}

static void emit_mov_zp_imm(Stm8EncCtx *ctx, uint8_t dst_zp, uint8_t imm8) {
    /* MOV longmem, #imm -> 35 imm 00 dst_zp */
    emit_u8(ctx, 0x35u);
    emit_u8(ctx, imm8);
    emit_u8(ctx, 0x00u);
    emit_u8(ctx, dst_zp);
}

static void emit_sext_a_to_hi(Stm8EncCtx *ctx, uint8_t d_hi) {
    /* clr d_hi (2B); tnz a (1B); jrpl +2 (2B); dec d_hi (2B) */
    emit_u8(ctx, 0x3Fu); emit_u8(ctx, d_hi);
    emit_u8(ctx, 0x4Du);
    emit_u8(ctx, 0x2Au); emit_u8(ctx, 0x02u);
    emit_u8(ctx, 0x3Au); emit_u8(ctx, d_hi);
}

static void emit_cond_br_blk(Stm8EncCtx *ctx, MCond cc, uint32_t dst_b) {
    if (stm8_can_short_br(ctx, dst_b)) {
        emit_u8(ctx, stm8_jr_opcode(cc));
        uint64_t p = cur_pos(ctx);
        emit_u8(ctx, 0u);
        add_fixup(ctx, STM8_FIX_REL8_BLK, p, dst_b);
    } else {
        MCond inv = pir_asm_invert_cond(cc);
        emit_u8(ctx, stm8_jr_opcode(inv));
        emit_u8(ctx, 0x03u); /* skip 3-byte JP */
        emit_u8(ctx, 0xCCu);
        uint64_t p = cur_pos(ctx);
        emit_u16_be(ctx, 0u);
        add_fixup(ctx, STM8_FIX_ABS16_BLK, p, dst_b);
    }
}

static MCond emit_cmp(Stm8EncCtx *ctx, uint8_t w, MPReg lhs, const MOperand *rhs, MCond cc) {
    if (w == 1u) {
        if (rhs->kind == MOP_IMM) {
            uint8_t imm8 = (uint8_t)(rhs->u.imm & 0xFF);
            if (imm8 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
                emit_u8(ctx, 0x3Du); emit_u8(ctx, stm8_zp_lo(lhs)); /* tnz lhs_lo */
                if (cc == MCOND_LT) return MCOND_MI;
                if (cc == MCOND_GE) return MCOND_PL;
                return cc;
            }
            emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(lhs)); /* ld a, lhs_lo */
            emit_u8(ctx, 0xA1u); emit_u8(ctx, imm8);            /* cp a, #imm8 */
            return cc;
        }
        emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(lhs));
        emit_u8(ctx, 0xB1u); emit_u8(ctx, stm8_zp_lo(rhs->u.preg));
        return cc;
    }

    emit_load_x(ctx, lhs);
    if (rhs->kind == MOP_IMM) {
        uint16_t imm16 = (uint16_t)rhs->u.imm;
        if (imm16 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
            emit_u8(ctx, 0x5Du); /* tnzw x */
            if (cc == MCOND_LT) return MCOND_MI;
            if (cc == MCOND_GE) return MCOND_PL;
            return cc;
        }
        emit_u8(ctx, 0xA3u); emit_u16_be(ctx, imm16); /* cpw x, #imm16 */
        return cc;
    }
    emit_u8(ctx, 0xB3u); emit_u8(ctx, stm8_zp_hi(rhs->u.preg)); /* cpw x, rhs_hi */
    return cc;
}

static void stm8_enc_emit_inst(Stm8EncCtx *ctx, const MFunc *mf, const MInst *ins,
                               bool invert_br, uint32_t inv_tgt) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint16_t v = (uint16_t)ins->ops[1].u.imm;
            if (ins->width == 1u) {
                uint8_t v8 = (uint8_t)(v & 0xFFu);
                if (v8 == 0u) { emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_lo(d)); }
                else          { emit_mov_zp_imm(ctx, stm8_zp_lo(d), v8); }
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (!(ctx->cache.x_has_imm && ctx->cache.x_imm == v)) {
                    if (v == 0u) { emit_u8(ctx, 0x5Fu); }
                    else         { emit_u8(ctx, 0xAEu); emit_u16_be(ctx, v); }
                }
                bool skip_zp = (ins->aux_id == 1u);
                emit_store_x_opt(ctx, d, skip_zp);
                if (skip_zp) {
                    ctx->cache.x_has_imm = true;
                    ctx->cache.x_imm     = v;
                } else {
                    stm8_cache_set_imm(&ctx->cache, d, v);
                }
            }
            return;
        }

        case MI_AVR_MOV:
        case MI_COPY: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d == s) return;
            if (ins->width == 1u) {
                emit_mov_zp(ctx, stm8_zp_lo(d), stm8_zp_lo(s));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                uint32_t sidx = (uint32_t)s & 15u;
                bool had_sym = (s != STM8_SP) && ctx->cache.reg_sym_ok[sidx];
                const char *sym = ctx->cache.reg_sym[sidx];
                int64_t soff = ctx->cache.reg_sym_off[sidx];
                bool had_imm = (s != STM8_SP) && ctx->cache.reg_imm_ok[sidx];
                uint16_t simm = ctx->cache.reg_imm[sidx];
                emit_load_x(ctx, s);
                emit_store_x(ctx, d);
                if (had_sym && d != STM8_SP) stm8_cache_set_sym(&ctx->cache, d, sym, soff);
                if (had_imm && d != STM8_SP) stm8_cache_set_imm(&ctx->cache, d, simm);
            }
            return;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off     = ins->ops[1].u.sym.offset;
            emit_u8(ctx, 0xAEu); /* ldw x, #sym+off */
            emit_sym_rel16(ctx, sym, off);
            emit_store_x(ctx, d);
            stm8_cache_set_sym(&ctx->cache, d, sym, off);
            return;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            emit_u8(ctx, 0x96u);
            emit_store_x(ctx, d);
            return;
        }

        case MI_AVR_OUT_SP: {
            MPReg s = ins->ops[0].u.preg;
            emit_load_x(ctx, s);
            emit_u8(ctx, 0x94u);
            return;
        }

        case MI_AVR_ADJ_SP: {
            int64_t delta = ins->ops[0].u.imm;
            if (delta == 0) return;
            if (delta > 0 && delta <= 255) {
                emit_u8(ctx, 0x5Bu); emit_u8(ctx, (uint8_t)delta);
            } else if (delta < 0 && -delta <= 255) {
                emit_u8(ctx, 0x52u); emit_u8(ctx, (uint8_t)(-delta));
            } else {
                emit_u8(ctx, 0x96u);
                emit_u8(ctx, 0x1Cu); emit_u16_be(ctx, (uint16_t)(int16_t)delta);
                emit_u8(ctx, 0x94u);
                stm8_cache_kill_x(&ctx->cache);
            }
            return;
        }

        case MI_AVR_PUSH: {
            MPReg s = ins->ops[0].u.preg;
            emit_load_x(ctx, s);
            emit_u8(ctx, 0x89u); /* pushw x */
            return;
        }

        case MI_AVR_POP: {
            MPReg d = ins->ops[0].u.preg;
            emit_u8(ctx, 0x85u); /* popw x */
            emit_store_x(ctx, d);
            return;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint8_t w = ins->width;
            uint32_t bidx = (uint32_t)b & 15u;

            if (b == STM8_SP && disp >= 0 && disp <= 255) {
                if (w == 1u) {
                    emit_u8(ctx, 0x7Bu); emit_u8(ctx, (uint8_t)disp);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                    if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    emit_u8(ctx, 0x1Eu); emit_u8(ctx, (uint8_t)disp);
                    emit_store_x_opt(ctx, d, ins->aux_id == 1u);
                }
                return;
            }

            if (b != STM8_SP && ctx->cache.reg_sym_ok[bidx]) {
                const char *sym = ctx->cache.reg_sym[bidx];
                int64_t soff = ctx->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    emit_u8(ctx, 0xC6u); emit_sym_rel16(ctx, sym, soff);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                    if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    emit_u8(ctx, 0xCEu); emit_sym_rel16(ctx, sym, soff);
                    emit_store_x_opt(ctx, d, ins->aux_id == 1u);
                }
                return;
            }

            emit_load_x(ctx, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                emit_u8(ctx, 0x1Cu); emit_u16_be(ctx, (uint16_t)disp);
                stm8_cache_kill_x(&ctx->cache);
                eff = 0u;
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                if (eff == 0u)        { emit_u8(ctx, 0xF6u); }
                else if (eff <= 255u) { emit_u8(ctx, 0xE6u); emit_u8(ctx, (uint8_t)eff); }
                else                  { emit_u8(ctx, 0xD6u); emit_u16_be(ctx, eff); }
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (eff == 0u)        { emit_u8(ctx, 0xFEu); }
                else if (eff <= 255u) { emit_u8(ctx, 0xEEu); emit_u8(ctx, (uint8_t)eff); }
                else                  { emit_u8(ctx, 0xDEu); emit_u16_be(ctx, eff); }
                emit_store_x_opt(ctx, d, ins->aux_id == 1u);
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
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(s));
                    emit_u8(ctx, 0x6Bu); emit_u8(ctx, (uint8_t)disp);
                } else {
                    emit_load_x(ctx, s);
                    emit_u8(ctx, 0x1Fu); emit_u8(ctx, (uint8_t)disp);
                }
                return;
            }

            if (b != STM8_SP && ctx->cache.reg_sym_ok[bidx]) {
                const char *sym = ctx->cache.reg_sym[bidx];
                int64_t soff = ctx->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(s));
                    emit_u8(ctx, 0xC7u); emit_sym_rel16(ctx, sym, soff);
                } else {
                    emit_load_x(ctx, s);
                    emit_u8(ctx, 0xCFu); emit_sym_rel16(ctx, sym, soff);
                }
                return;
            }

            emit_load_x(ctx, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                emit_u8(ctx, 0x1Cu); emit_u16_be(ctx, (uint16_t)disp);
                stm8_cache_kill_x(&ctx->cache);
                eff = 0u;
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(s));
                if (eff == 0u)        { emit_u8(ctx, 0xF7u); }
                else if (eff <= 255u) { emit_u8(ctx, 0xE7u); emit_u8(ctx, (uint8_t)eff); }
                else                  { emit_u8(ctx, 0xD7u); emit_u16_be(ctx, eff); }
            } else {
                emit_u8(ctx, 0x90u); emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(s));
                if (eff == 0u)        { emit_u8(ctx, 0xFFu); }
                else if (eff <= 255u) { emit_u8(ctx, 0xEFu); emit_u8(ctx, (uint8_t)eff); }
                else                  { emit_u8(ctx, 0xDFu); emit_u16_be(ctx, eff); }
            }
            return;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0xBBu); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (ctx->cache.x_has_reg && ctx->cache.x_reg == b && a != b) {
                    MPReg tmp = a; a = b; b = tmp;
                }
                emit_load_x(ctx, a);
                emit_u8(ctx, 0x72u); emit_u8(ctx, 0xBBu); emit_u8(ctx, 0x00u); emit_u8(ctx, stm8_zp_hi(b));
                emit_store_x(ctx, d);
            }
            return;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0xB0u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_load_x(ctx, a);
                emit_u8(ctx, 0x72u); emit_u8(ctx, 0xB0u); emit_u8(ctx, 0x00u); emit_u8(ctx, stm8_zp_hi(b));
                emit_store_x(ctx, d);
            }
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                uint8_t v = (uint8_t)(imm & 0xFFu);
                if (v == 0u) {
                    if (d != a) { emit_mov_zp(ctx, stm8_zp_lo(d), stm8_zp_lo(a)); stm8_cache_kill_reg(&ctx->cache, d); }
                } else if (d == a && v == 1u) {
                    emit_u8(ctx, 0x3Cu); emit_u8(ctx, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else if (d == a && v == 0xFFu) {
                    emit_u8(ctx, 0x3Au); emit_u8(ctx, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                    emit_u8(ctx, 0xABu); emit_u8(ctx, v);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                }
            } else {
                uint32_t aidx = (uint32_t)a & 15u;
                bool had_sym = (a != STM8_SP) && ctx->cache.reg_sym_ok[aidx];
                const char *sym = ctx->cache.reg_sym[aidx];
                int64_t soff = ctx->cache.reg_sym_off[aidx] + (int64_t)(int16_t)imm;
                emit_load_x(ctx, a);
                if (imm == 1u)           { emit_u8(ctx, 0x5Cu); }
                else if (imm == 2u)      { emit_u8(ctx, 0x5Cu); emit_u8(ctx, 0x5Cu); }
                else if (imm == 0xFFFFu) { emit_u8(ctx, 0x5Au); }
                else if (imm == 0xFFFEu) { emit_u8(ctx, 0x5Au); emit_u8(ctx, 0x5Au); }
                else if (imm != 0u)      { emit_u8(ctx, 0x1Cu); emit_u16_be(ctx, imm); }
                emit_store_x(ctx, d);
                if (had_sym && d != STM8_SP) stm8_cache_set_sym(&ctx->cache, d, sym, soff);
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint8_t op = (ins->op == MI_AVR_AND) ? 0xB4u : (ins->op == MI_AVR_OR) ? 0xBAu : 0xB8u;
            emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
            emit_u8(ctx, op);    emit_u8(ctx, stm8_zp_lo(b));
            emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
            if (ins->width >= 2u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                emit_u8(ctx, op);    emit_u8(ctx, stm8_zp_hi(b));
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_hi(d));
            }
            stm8_cache_kill_reg(&ctx->cache, d);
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
                    if (m == 0u)        { emit_u8(ctx, 0x3Fu); emit_u8(ctx, da[i]); }
                    else if (m == 0xFFu) { emit_mov_zp(ctx, da[i], aa[i]); }
                    else {
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, aa[i]);
                        emit_u8(ctx, 0xA4u); emit_u8(ctx, m);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, da[i]);
                    }
                } else if (ins->op == MI_AVR_ORI) {
                    if (m == 0u)        { emit_mov_zp(ctx, da[i], aa[i]); }
                    else if (m == 0xFFu) { emit_mov_zp_imm(ctx, da[i], 0xFFu); }
                    else {
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, aa[i]);
                        emit_u8(ctx, 0xAAu); emit_u8(ctx, m);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, da[i]);
                    }
                } else {
                    if (m == 0u)        { emit_mov_zp(ctx, da[i], aa[i]); }
                    else if (m == 0xFFu && d == a) { emit_u8(ctx, 0x33u); emit_u8(ctx, da[i]); }
                    else if (m == 0xFFu) {
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, aa[i]);
                        emit_u8(ctx, 0x43u);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, da[i]);
                    } else {
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, aa[i]);
                        emit_u8(ctx, 0xA8u); emit_u8(ctx, m);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, da[i]);
                    }
                }
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            emit_mov_zp(ctx, stm8_zp_lo(d), stm8_zp_lo(s));
            emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_hi(d));
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(s));
            if (d != s) { emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d)); }
            emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0x97u); /* ld xl, a */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0x42u); /* mul x, a */
                emit_u8(ctx, 0x9Fu); /* ld a, xl */
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
            } else {
                /* 1) T0:T1 = a_lo * b_lo */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0x97u);
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0x42u);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
                /* 2) T0 += lo(a_hi * b_lo) */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                emit_u8(ctx, 0x97u);
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0x42u);
                emit_u8(ctx, 0x9Fu);
                emit_u8(ctx, 0xBBu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T0);
                /* 3) d_hi = T0 + lo(a_lo * b_hi); d_lo = T1 */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0x97u);
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(b));
                emit_u8(ctx, 0x42u);
                emit_u8(ctx, 0x9Fu);
                emit_u8(ctx, 0xBBu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_hi(d));
                emit_mov_zp(ctx, stm8_zp_lo(d), STM8_T1);
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg a   = ins->ops[2].u.preg, b   = ins->ops[3].u.preg;
            emit_load_x(ctx, a);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T4);
            emit_load_x(ctx, b);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T6);
            /* T2:T3 = T5 * T7 */
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T5); emit_u8(ctx, 0x97u);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T7); emit_u8(ctx, 0x42u);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T2);
            /* T0:T1 = T4 * T6 */
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T4); emit_u8(ctx, 0x97u);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T6); emit_u8(ctx, 0x42u);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
            /* Cross 1: T4 * T7 -> T0:T1:T2 */
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T4); emit_u8(ctx, 0x97u);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T7); emit_u8(ctx, 0x42u);
            emit_u8(ctx, 0x9Fu); emit_u8(ctx, 0xBBu); emit_u8(ctx, STM8_T2); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T2);
            emit_u8(ctx, 0x9Eu); emit_u8(ctx, 0xB9u); emit_u8(ctx, STM8_T1); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T1);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T0); emit_u8(ctx, 0xA9u); emit_u8(ctx, 0x00u); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T0);
            /* Cross 2: T5 * T6 -> T0:T1:T2 */
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T5); emit_u8(ctx, 0x97u);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T6); emit_u8(ctx, 0x42u);
            emit_u8(ctx, 0x9Fu); emit_u8(ctx, 0xBBu); emit_u8(ctx, STM8_T2); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T2);
            emit_u8(ctx, 0x9Eu); emit_u8(ctx, 0xB9u); emit_u8(ctx, STM8_T1); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T1);
            emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T0); emit_u8(ctx, 0xA9u); emit_u8(ctx, 0x00u); emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T0);
            if (ins->is_signed) {
                /* tnz T4 (2B); jrpl +8 (2B); ldw x, T0 (2B); subw x, 0x00T6 (4B); ldw T0, x (2B) */
                emit_u8(ctx, 0x3Du); emit_u8(ctx, STM8_T4);
                emit_u8(ctx, 0x2Au); emit_u8(ctx, 0x08u);
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0x72u); emit_u8(ctx, 0xB0u); emit_u8(ctx, 0x00u); emit_u8(ctx, STM8_T6);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
                /* tnz T6 (2B); jrpl +8 (2B); ldw x, T0 (2B); subw x, 0x00T4 (4B); ldw T0, x (2B) */
                emit_u8(ctx, 0x3Du); emit_u8(ctx, STM8_T6);
                emit_u8(ctx, 0x2Au); emit_u8(ctx, 0x08u);
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0x72u); emit_u8(ctx, 0xB0u); emit_u8(ctx, 0x00u); emit_u8(ctx, STM8_T4);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
            }
            emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T2);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, stm8_zp_hi(dlo));
            emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, stm8_zp_hi(dhi));
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, dlo);
            stm8_cache_kill_reg(&ctx->cache, dhi);
            stm8_cache_set_x(&ctx->cache, dhi);
            return;
        }

        case MI_AVR_UDIV: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            bool is_rem = (ins->aux_id != 0u);
            if (ins->width == 1u) {
                emit_u8(ctx, 0x4Fu); /* clr a */
                emit_u8(ctx, 0x95u); /* ld xh, a */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0x97u); /* ld xl, a */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0x62u); /* div x, a */
                if (!is_rem) emit_u8(ctx, 0x9Fu); /* ld a, xl */
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_x(&ctx->cache);
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_load_x(ctx, a);
                emit_u8(ctx, 0x90u); emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(b)); /* ldw y, b */
                emit_u8(ctx, 0x65u); /* divw x, y */
                if (is_rem) {
                    emit_u8(ctx, 0x90u); emit_u8(ctx, 0xBFu); emit_u8(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_x(&ctx->cache);
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    emit_store_x(ctx, d);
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
            uint8_t op8  = (ins->op == MI_AVR_SHLI) ? 0x48u : (ins->op == MI_AVR_SHRI) ? 0x44u : 0x47u;
            uint8_t op16 = (ins->op == MI_AVR_SHLI) ? 0x58u : (ins->op == MI_AVR_SHRI) ? 0x54u : 0x57u;
            if (w == 1u) {
                if (s == 0u) {
                    emit_mov_zp(ctx, stm8_zp_lo(d), stm8_zp_lo(a));
                } else if (s == 4u && ins->op != MI_AVR_SARI) {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                    emit_u8(ctx, 0x4Eu); /* swap a */
                    emit_u8(ctx, 0xA4u); emit_u8(ctx, (ins->op == MI_AVR_SHLI) ? 0xF0u : 0x0Fu);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                } else {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                    for (uint32_t i = 0u; i < s; ++i) emit_u8(ctx, op8);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                }
                stm8_cache_kill_reg(&ctx->cache, d);
                return;
            }
            if (s == 0u) {
                if (d != a) { emit_load_x(ctx, a); emit_store_x(ctx, d); }
                return;
            }
            if (s == 8u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_mov_zp(ctx, stm8_zp_hi(d), stm8_zp_lo(a));
                    emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_lo(d));
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_mov_zp(ctx, stm8_zp_lo(d), stm8_zp_hi(a));
                    emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_hi(d));
                } else {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                    emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                }
                stm8_cache_kill_reg(&ctx->cache, d);
                return;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                    emit_u8(ctx, 0x46u); /* rrc a */
                    emit_u8(ctx, 0x4Fu); /* clr a */
                    emit_u8(ctx, 0x46u); /* rrc a */
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_hi(d));
                    emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                    emit_u8(ctx, 0x48u); /* sll a */
                    emit_u8(ctx, 0x4Fu); /* clr a */
                    emit_u8(ctx, 0x49u); /* rlc a */
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                    emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    emit_u8(ctx, 0x5Fu); /* clrw x */
                    emit_u8(ctx, 0x3Du); emit_u8(ctx, stm8_zp_hi(a)); /* tnz a_hi */
                    emit_u8(ctx, 0x2Au); emit_u8(ctx, 0x01u);        /* jrpl +1 */
                    emit_u8(ctx, 0x5Au); /* decw x */
                    emit_store_x(ctx, d);
                }
                return;
            }
            if (s < 8u) {
                emit_load_x(ctx, a);
                for (uint32_t i = 0u; i < s; ++i) emit_u8(ctx, op16);
                emit_store_x(ctx, d);
                return;
            }
            if (ins->op == MI_AVR_SHLI) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) emit_u8(ctx, 0x48u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_hi(d));
                emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_lo(d));
            } else if (ins->op == MI_AVR_SHRI) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) emit_u8(ctx, 0x44u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_hi(d));
            } else {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) emit_u8(ctx, 0x47u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                uint8_t op8 = (ins->op == MI_AVR_SHL) ? 0x48u : (ins->op == MI_AVR_SHR) ? 0x44u : 0x47u;
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0xA4u); emit_u8(ctx, 0x07u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(a));
                emit_u8(ctx, 0x3Du); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0x27u); emit_u8(ctx, 0x05u); /* jreq +5 (1+2+2) */
                emit_u8(ctx, op8);
                emit_u8(ctx, 0x3Au); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0x26u); emit_u8(ctx, 0xFBu); /* jrne -5 */
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                uint8_t op16 = (ins->op == MI_AVR_SHL) ? 0x58u : (ins->op == MI_AVR_SHR) ? 0x54u : 0x57u;
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(b));
                emit_u8(ctx, 0xA4u); emit_u8(ctx, 0x0Fu);
                emit_load_x(ctx, a);
                emit_u8(ctx, 0x4Du); /* tnz a */
                emit_u8(ctx, 0x27u); emit_u8(ctx, 0x04u); /* jreq +4 (1+1+2) */
                emit_u8(ctx, op16);
                emit_u8(ctx, 0x4Au); /* dec a */
                emit_u8(ctx, 0x26u); emit_u8(ctx, 0xFCu); /* jrne -4 */
                emit_store_x(ctx, d);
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
                /* clr d_lo (2B); <cmp>; jr<inv> +2 (2B); inc d_lo (2B) */
                emit_u8(ctx, 0x3Fu); emit_u8(ctx, stm8_zp_lo(d));
                MCond cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[2], orig_cc);
                MCond inv = pir_asm_invert_cond(cc);
                emit_u8(ctx, stm8_jr_opcode(inv)); emit_u8(ctx, 0x02u);
                emit_u8(ctx, 0x3Cu); emit_u8(ctx, stm8_zp_lo(d));
            } else {
                MCond cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[2], orig_cc);
                if (cc == MCOND_CC) {
                    /* Branchless unsigned '<': C=1 -> clr a; rlc a; ld d_lo, a (4B) */
                    emit_u8(ctx, 0x4Fu);
                    emit_u8(ctx, 0x49u);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                } else if (cc == MCOND_CS) {
                    /* Branchless unsigned '>=': C=0 -> ccf; clr a; rlc a; ld d_lo, a (5B) */
                    emit_u8(ctx, 0x8Cu);
                    emit_u8(ctx, 0x4Fu);
                    emit_u8(ctx, 0x49u);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                } else {
                    /* jr<cc> +3 (2B); clr a (1B); jra +2 (2B); ld a, #1 (2B); ld d_lo, a (2B) */
                    emit_u8(ctx, stm8_jr_opcode(cc)); emit_u8(ctx, 0x03u);
                    emit_u8(ctx, 0x4Fu);
                    emit_u8(ctx, 0x20u); emit_u8(ctx, 0x02u);
                    emit_u8(ctx, 0xA6u); emit_u8(ctx, 0x01u);
                    emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                }
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            emit_u8(ctx, 0x3Du); emit_u8(ctx, stm8_zp_lo(cond)); /* tnz cond_lo */
            emit_u8(ctx, 0x27u); emit_u8(ctx, 0x04u);           /* jreq +4 (2+2) */
            if (ins->width == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(tv));
                emit_u8(ctx, 0x20u); emit_u8(ctx, 0x02u);
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(fv));
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(tv));
                emit_u8(ctx, 0x20u); emit_u8(ctx, 0x02u);
                emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(fv));
                emit_store_x(ctx, d);
            }
            return;
        }

        case MI_AVR_JMP: {
            uint32_t dst_b = redir_blk(ctx, ins->ops[0].u.block_id);
            if (stm8_can_short_br(ctx, dst_b)) {
                emit_u8(ctx, 0x20u); /* jra rel8 */
                uint64_t p = cur_pos(ctx);
                emit_u8(ctx, 0u);
                add_fixup(ctx, STM8_FIX_REL8_BLK, p, dst_b);
            } else {
                emit_u8(ctx, 0xCCu); /* jp abs16 */
                uint64_t p = cur_pos(ctx);
                emit_u16_be(ctx, 0u);
                add_fixup(ctx, STM8_FIX_ABS16_BLK, p, dst_b);
            }
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t dst_b = invert_br ? inv_tgt : redir_blk(ctx, ins->ops[1].u.block_id);
            MCond cc = (ins->op == MI_AVR_BR_NZ) ? MCOND_NE : MCOND_EQ;
            if (invert_br) cc = pir_asm_invert_cond(cc);
            if (ins->width == 1u) {
                emit_u8(ctx, 0x3Du); emit_u8(ctx, stm8_zp_lo(r));
            } else {
                emit_load_x(ctx, r);
                emit_u8(ctx, 0x5Du); /* tnzw x */
            }
            emit_cond_br_blk(ctx, cc, dst_b);
            return;
        }

        case MI_AVR_BR_CMP: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc  = ins->ops[2].u.cond;
            uint32_t dst_b = invert_br ? inv_tgt : redir_blk(ctx, ins->ops[3].u.block_id);
            if (invert_br) cc = pir_asm_invert_cond(cc);
            cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[1], cc);
            emit_cond_br_blk(ctx, cc, dst_b);
            return;
        }

        case MI_AVR_CALL: {
            emit_u8(ctx, 0xCDu);
            emit_sym_rel16(ctx, ins->ops[0].u.sym.name, 0);
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            emit_load_x(ctx, fn_r);
            emit_u8(ctx, 0xFDu); /* call (x) */
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx_r   = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            emit_load_x(ctx, idx_r);
            emit_u8(ctx, 0xA3u); emit_u16_be(ctx, (uint16_t)jt->num_entries); /* cpw x, #n */
            emit_u8(ctx, 0x25u); emit_u8(ctx, 0x03u);                         /* jrult +3 */
            emit_u8(ctx, 0xCCu);
            uint64_t dp = cur_pos(ctx);
            emit_u16_be(ctx, 0u);
            add_fixup(ctx, STM8_FIX_ABS16_BLK, dp, def_b);
            emit_u8(ctx, 0x58u); /* sllw x */
            emit_u8(ctx, 0xDEu); /* ldw x, (jt, x) */
            uint64_t jp = cur_pos(ctx);
            emit_u16_be(ctx, 0u);
            add_fixup(ctx, STM8_FIX_ABS16_JT, jp, jtid);
            emit_u8(ctx, 0xFCu); /* jp (x) */
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_RET:
            emit_u8(ctx, 0x81u);
            stm8_cache_reset(&ctx->cache);
            return;

        case MI_AVR_TRAP:
            emit_u8(ctx, 0xCDu);
            emit_sym_rel16(ctx, "__pir_stm8_trap", 0);
            stm8_cache_reset(&ctx->cache);
            return;

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            emit_u8(ctx, 0x8Au); emit_u8(ctx, 0x9Bu); /* push cc; sim */
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                emit_u8(ctx, 0xF6u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_u8(ctx, 0xFEu);
                emit_store_x(ctx, d);
            }
            emit_u8(ctx, 0x86u); /* pop cc */
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg s = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            emit_u8(ctx, 0x8Au); emit_u8(ctx, 0x9Bu);
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(s));
                emit_u8(ctx, 0xF7u);
            } else {
                emit_u8(ctx, 0x90u); emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(s));
                emit_u8(ctx, 0xFFu);
            }
            emit_u8(ctx, 0x86u);
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit_u8(ctx, 0x8Au); emit_u8(ctx, 0x9Bu);
            emit_load_x(ctx, p);
            emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
            if (ins->width == 1u) {
                emit_u8(ctx, 0xF6u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T3);
                switch (rop) {
                    case PIR_RMW_XCHG: emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_ADD:  emit_u8(ctx, 0xBBu); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_SUB:  emit_u8(ctx, 0xB0u); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_AND:  emit_u8(ctx, 0xB4u); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_OR:   emit_u8(ctx, 0xBAu); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_XOR:  emit_u8(ctx, 0xB8u); emit_u8(ctx, stm8_zp_lo(v)); break;
                    case PIR_RMW_NAND: emit_u8(ctx, 0xB4u); emit_u8(ctx, stm8_zp_lo(v)); emit_u8(ctx, 0x43u); break;
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        emit_u8(ctx, 0xB1u); emit_u8(ctx, stm8_zp_lo(v));
                        emit_u8(ctx, stm8_jr_opcode(keep)); emit_u8(ctx, 0x02u);
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(v));
                        break;
                    }
                }
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xF7u);
                emit_mov_zp(ctx, stm8_zp_lo(d), STM8_T3);
                emit_u8(ctx, 0x86u);
            } else {
                emit_u8(ctx, 0xFEu);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T2);
                switch (rop) {
                    case PIR_RMW_XCHG:
                        emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(v));
                        break;
                    case PIR_RMW_ADD:
                        emit_u8(ctx, 0x72u); emit_u8(ctx, 0xBBu); emit_u8(ctx, 0x00u); emit_u8(ctx, stm8_zp_hi(v));
                        break;
                    case PIR_RMW_SUB:
                        emit_u8(ctx, 0x72u); emit_u8(ctx, 0xB0u); emit_u8(ctx, 0x00u); emit_u8(ctx, stm8_zp_hi(v));
                        break;
                    case PIR_RMW_AND:
                    case PIR_RMW_OR:
                    case PIR_RMW_XOR:
                    case PIR_RMW_NAND: {
                        uint8_t op = (rop == PIR_RMW_OR) ? 0xBAu : (rop == PIR_RMW_XOR) ? 0xB8u : 0xB4u;
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T3);
                        emit_u8(ctx, op);    emit_u8(ctx, stm8_zp_lo(v));
                        if (rop == PIR_RMW_NAND) emit_u8(ctx, 0x43u);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T5);
                        emit_u8(ctx, 0xB6u); emit_u8(ctx, STM8_T2);
                        emit_u8(ctx, op);    emit_u8(ctx, stm8_zp_hi(v));
                        if (rop == PIR_RMW_NAND) emit_u8(ctx, 0x43u);
                        emit_u8(ctx, 0xB7u); emit_u8(ctx, STM8_T4);
                        emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T4);
                        break;
                    }
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        emit_u8(ctx, 0xB3u); emit_u8(ctx, stm8_zp_hi(v));
                        emit_u8(ctx, stm8_jr_opcode(keep)); emit_u8(ctx, 0x02u);
                        emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(v));
                        break;
                    }
                }
                emit_u8(ctx, 0x90u); emit_u8(ctx, 0x93u); /* ldw y, x */
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xFFu); /* ldw (x), y */
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T2);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, stm8_zp_hi(d));
                emit_u8(ctx, 0x86u);
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            emit_u8(ctx, 0x8Au); emit_u8(ctx, 0x9Bu);
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                emit_u8(ctx, 0xF6u);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d_old));
                emit_u8(ctx, 0xB1u); emit_u8(ctx, stm8_zp_lo(exp));
                emit_u8(ctx, 0x26u); emit_u8(ctx, 0x07u); /* jrne +7 */
                emit_u8(ctx, 0xB6u); emit_u8(ctx, stm8_zp_lo(des));
                emit_u8(ctx, 0xF7u);
                emit_u8(ctx, 0xA6u); emit_u8(ctx, 0x01u);
                emit_u8(ctx, 0x20u); emit_u8(ctx, 0x01u); /* jra +1 */
                emit_u8(ctx, 0x4Fu);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d_ok));
                emit_u8(ctx, 0x86u);
            } else {
                emit_u8(ctx, 0xBFu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0xFEu);
                emit_u8(ctx, 0xBFu); emit_u8(ctx, stm8_zp_hi(d_old));
                emit_u8(ctx, 0xB3u); emit_u8(ctx, stm8_zp_hi(exp));
                emit_u8(ctx, 0x26u); emit_u8(ctx, 0x0Au); /* jrne +10 (2+3+1+2+2) */
                emit_u8(ctx, 0xBEu); emit_u8(ctx, STM8_T0);
                emit_u8(ctx, 0x90u); emit_u8(ctx, 0xBEu); emit_u8(ctx, stm8_zp_hi(des));
                emit_u8(ctx, 0xFFu);
                emit_u8(ctx, 0xA6u); emit_u8(ctx, 0x01u);
                emit_u8(ctx, 0x20u); emit_u8(ctx, 0x01u); /* jra +1 */
                emit_u8(ctx, 0x4Fu);
                emit_u8(ctx, 0xB7u); emit_u8(ctx, stm8_zp_lo(d_ok));
                emit_u8(ctx, 0x86u);
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d_old);
            stm8_cache_kill_reg(&ctx->cache, d_ok);
            return;
        }

        default:
            pir_asm_unexpected_op("stm8_enc", ins->op);
            ctx->encode_err = true;
            return;
    }
}

static bool stm8_emit_blocks_pass(Stm8EncCtx *ctx, const MFunc *mf,
                                  const bool *blk_skip, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb && !ctx->encode_err; ++b) {
        actual_blk_off[b] = cur_pos(ctx);
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        stm8_cache_reset(&ctx->cache);

        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip && blk_skip[next_b]) next_b++;
        const MBlock *blk = &mf->blocks.data[b];
        Stm8TailPlan tp = stm8_plan_block_tail(blk, ctx->blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len && !ctx->encode_err; ++j) {
            if (tp.skip_last_jmp && j == tp.last_idx) continue;
            const MInst *ins = &blk->insts.data[j];
            bool inv = (tp.invert_br && j == tp.prev_idx);
#ifdef PIR_VERIFY_ALL
            uint64_t before = cur_pos(ctx);
#endif
            stm8_enc_emit_inst(ctx, mf, ins, inv, tp.inv_tgt_blk);
#ifdef PIR_VERIFY_ALL
            if (!ctx->encode_err && !ctx->force_long_br) {
                uint64_t enc_bytes = cur_pos(ctx) - before;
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
    actual_blk_off[nb] = cur_pos(ctx);
    return !ctx->encode_err;
}

static bool stm8_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)em; (void)mod; (void)target;
    return true;
}

static bool stm8_obj_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Stm8EncCtx *ctx       = (Stm8EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb           = mf->blocks.len;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        /* Emit each function in its own .text.<name> section for pirld --gc-sections. */
        size_t nlen = strlen(fn->name);
        char *sec_name = (char *)malloc(nlen + 8u);
        if (!sec_name) abort();
        memcpy(sec_name, ".text.", 6u);
        memcpy(sec_name + 6u, fn->name, nlen + 1u);
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, sec_name, true, false, false, false);
        free(sec_name);
    }
    if (ctx->obj->secs[ctx->cur_sec].len == 0u) {
        ctx->obj->secs[ctx->cur_sec].align = 1u;
    }
    ctx->cur_fn_idx = mf->fn_index;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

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
    blk_est_off[nb]  = est_cur;
    ctx->blk_est_off = blk_est_off;

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 1u);
    uint64_t fn_start         = cur_pos(ctx);
    ctx->fn_start             = fn_start;
    uint32_t fn_sym           = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                   fn_start, 0u, stm8_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    uint64_t *jt_off         = mf->jtables.len ? (uint64_t *)calloc(mf->jtables.len, sizeof(uint64_t)) : NULL;
    if (!actual_blk_off || (mf->jtables.len && !jt_off)) abort();

    bool ok = false;
    /* Pass 0: conservative upper-bound estimates.
     * Pass 1: tighten blk_est_off to exact Pass-0 block offsets so every branch
     *         whose true distance is <= 122B shrinks from 5B/3B to 2B JRcc/JRA.
     * Pass 2: fallback with force_long_br if rel8 ever overflows. */
    for (uint32_t rlvl = 0u; rlvl < 3u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len       = 0u;
        ctx->encode_err    = false;
        ctx->force_long_br = (rlvl == 2u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        if (!stm8_emit_blocks_pass(ctx, mf, blk_skip, actual_blk_off)) {
            ok = false;
            break;
        }

        /* Emit switch jump tables right after function body in the same Flash section. */
        for (uint32_t t = 0u; t < mf->jtables.len; ++t) {
            jt_off[t] = cur_pos(ctx);
            const MJTable *jt = &mf->jtables.data[t];
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint32_t tb = redir_blk(ctx, jt->targets[e]);
                uint64_t ep = cur_pos(ctx);
                emit_u16_be(ctx, 0u);
                add_fixup(ctx, STM8_FIX_ABS16_BLK, ep, tb);
            }
        }

        bool rel8_overflow = false;
        bool need_anchor   = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const Stm8Fixup *fx = &ctx->fixups[fi];
            if (fx->kind == STM8_FIX_REL8_BLK) {
                uint64_t dst = actual_blk_off[fx->target_id];
                int64_t rel  = (int64_t)dst - (int64_t)(fx->pos + 1u);
                if (rel < -128 || rel > 127) {
                    rel8_overflow = true;
                    break;
                }
                patch_u8(ctx, fx->pos, (uint8_t)(int8_t)rel);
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
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t anchor = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const Stm8Fixup *fx = &ctx->fixups[fi];
                if (fx->kind == STM8_FIX_ABS16_BLK) {
                    int64_t add = (int64_t)(actual_blk_off[fx->target_id] - fn_start);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos, anchor, R_STM8_16, add);
                } else if (fx->kind == STM8_FIX_ABS16_JT) {
                    int64_t add = (int64_t)(jt_off[fx->target_id] - fn_start);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos, anchor, R_STM8_16, add);
                }
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir   = NULL;
    ctx->blk_est_off = NULL;
    free(jt_off);
    free(actual_blk_off);
    free(blk_est_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool stm8_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8EncCtx *ctx = (Stm8EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool stm8_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Stm8EncCtx *ctx = (Stm8EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_stm8_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Stm8EncCtx *ctx = (Stm8EncCtx *)calloc(1u, sizeof(Stm8EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = stm8_obj_emit_header;
    em->emit_function      = stm8_obj_emit_func;
    em->emit_globals       = stm8_obj_emit_globals;
    em->emit_module_footer = stm8_obj_emit_footer;
}

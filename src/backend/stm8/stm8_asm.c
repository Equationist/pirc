/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * STMicroelectronics STM8 (stm8-unknown-elf) ELF Assembly Emitter.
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
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    const uint32_t *blk_off;
    uint32_t        cur_blk;
    uint32_t        local_seq;
    bool            asm_err;
    Stm8Cache       cache;
} Stm8AsmCtx;

static bool stm8_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "a", "x", "y", "sp", "cc", "xl", "xh", "yl", "yh"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static uint32_t redir_blk(const Stm8AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static bool stm8_can_short_br(const Stm8AsmCtx *ctx, uint32_t tgt_blk) {
    if (!ctx->blk_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_off[tgt_blk] - ctx->blk_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_off[ctx->cur_blk + 1u] - ctx->blk_off[tgt_blk];
    }
    return dist <= 116u;
}

static void emit_sym(Stm8AsmCtx *ctx, const char *name) {
    pir_asm_emit_sym(ctx->base.out, ctx->base.target, name, NULL, stm8_needs_sym_quote);
}

static void emit_sym_off(Stm8AsmCtx *ctx, const char *name, int64_t off) {
    emit_sym(ctx, name);
    if (off > 0)      fprintf(ctx->base.out, "+%" PRId64, off);
    else if (off < 0) fprintf(ctx->base.out, "-%" PRId64, -off);
}

static void emit_load_x(Stm8AsmCtx *ctx, MPReg r) {
    FILE *out = ctx->base.out;
    if (r == STM8_SP) {
        fputs("\tldw x, sp\n", out);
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
    fprintf(out, "\tldw x, 0x%02x\n", (unsigned)stm8_zp_hi(r));
    stm8_cache_set_x(&ctx->cache, r);
}

static void emit_store_x(Stm8AsmCtx *ctx, MPReg r) {
    FILE *out = ctx->base.out;
    if (r == STM8_SP) {
        fputs("\tldw sp, x\n", out);
        stm8_cache_kill_x(&ctx->cache);
        return;
    }
    fprintf(out, "\tldw 0x%02x, x\n", (unsigned)stm8_zp_hi(r));
    stm8_cache_kill_reg(&ctx->cache, r);
    stm8_cache_set_x(&ctx->cache, r);
}

static void emit_store_x_opt(Stm8AsmCtx *ctx, MPReg r, bool skip_zp) {
    if (skip_zp && r != STM8_SP) {
        stm8_cache_kill_reg(&ctx->cache, r);
        stm8_cache_set_x(&ctx->cache, r);
        return;
    }
    emit_store_x(ctx, r);
}

static void emit_cond_br_blk(Stm8AsmCtx *ctx, MCond cc, uint32_t fn_idx, uint32_t dst_b) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (stm8_can_short_br(ctx, dst_b)) {
        fprintf(out, "\t%s %sBB%u_%u\n", stm8_jr_mnem(cc), lp, fn_idx, dst_b);
    } else {
        uint32_t skip = ctx->local_seq++;
        MCond inv = pir_asm_invert_cond(cc);
        fprintf(out, "\t%s %sbc_%u\n\tjp %sBB%u_%u\n%sbc_%u:\n",
                stm8_jr_mnem(inv), lp, skip, lp, fn_idx, dst_b, lp, skip);
    }
}

static void emit_sext_a_to_hi(Stm8AsmCtx *ctx, uint8_t d_hi) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t lpos = ctx->local_seq++;
    /* Assumes A already loaded and N flag reflects bit 7 of A; d_hi is even ZP addr. */
    fprintf(out, "\tclr 0x%02x\n\ttnz a\n\tjrpl %ssx_%u\n\tdec 0x%02x\n%ssx_%u:\n",
            (unsigned)d_hi, lp, lpos, (unsigned)d_hi, lp, lpos);
}

/* Emit compare for lhs vs rhs/imm and return effective branch condition (translating
 * LT/GE against 0 after TNZ/TNZW into MI/PL so stale V flag is never read). */
static MCond emit_cmp(Stm8AsmCtx *ctx, uint8_t w, MPReg lhs, const MOperand *rhs, MCond cc) {
    FILE *out = ctx->base.out;
    if (w == 1u) {
        if (rhs->kind == MOP_IMM) {
            uint8_t imm8 = (uint8_t)(rhs->u.imm & 0xFF);
            if (imm8 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
                fprintf(out, "\ttnz 0x%02x\n", (unsigned)stm8_zp_lo(lhs));
                if (cc == MCOND_LT) return MCOND_MI;
                if (cc == MCOND_GE) return MCOND_PL;
                return cc;
            }
            fprintf(out, "\tld a, 0x%02x\n\tcp a, #0x%02x\n",
                    (unsigned)stm8_zp_lo(lhs), (unsigned)imm8);
            return cc;
        }
        fprintf(out, "\tld a, 0x%02x\n\tcp a, 0x%02x\n",
                (unsigned)stm8_zp_lo(lhs), (unsigned)stm8_zp_lo(rhs->u.preg));
        return cc;
    }

    emit_load_x(ctx, lhs);
    if (rhs->kind == MOP_IMM) {
        uint16_t imm16 = (uint16_t)rhs->u.imm;
        if (imm16 == 0u && (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE)) {
            fputs("\ttnzw x\n", out);
            if (cc == MCOND_LT) return MCOND_MI;
            if (cc == MCOND_GE) return MCOND_PL;
            return cc;
        }
        fprintf(out, "\tcpw x, #0x%04x\n", (unsigned)imm16);
        return cc;
    }
    fprintf(out, "\tcpw x, 0x%02x\n", (unsigned)stm8_zp_hi(rhs->u.preg));
    return cc;
}

static void stm8_asm_emit_inst(Stm8AsmCtx *ctx, const MFunc *mf, const MInst *ins,
                               bool invert_br, uint32_t inv_tgt) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t fn_idx = mf->fn_index;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint16_t v = (uint16_t)ins->ops[1].u.imm;
            if (ins->width == 1u) {
                uint8_t v8 = (uint8_t)(v & 0xFFu);
                if (v8 == 0u) fprintf(out, "\tclr 0x%02x\n", (unsigned)stm8_zp_lo(d));
                else          fprintf(out, "\tmov 0x%02x, #0x%02x\n", (unsigned)stm8_zp_lo(d), (unsigned)v8);
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (!(ctx->cache.x_has_imm && ctx->cache.x_imm == v)) {
                    if (v == 0u) fputs("\tclrw x\n", out);
                    else         fprintf(out, "\tldw x, #0x%04x\n", (unsigned)v);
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
                fprintf(out, "\tmov 0x%02x, 0x%02x\n",
                        (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_lo(s));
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
            fputs("\tldw x, #", out);
            emit_sym_off(ctx, sym, off);
            fputc('\n', out);
            emit_store_x(ctx, d);
            stm8_cache_set_sym(&ctx->cache, d, sym, off);
            return;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            fputs("\tldw x, sp\n", out);
            emit_store_x(ctx, d);
            return;
        }

        case MI_AVR_OUT_SP: {
            MPReg s = ins->ops[0].u.preg;
            emit_load_x(ctx, s);
            fputs("\tldw sp, x\n", out);
            return;
        }

        case MI_AVR_ADJ_SP: {
            int64_t delta = ins->ops[0].u.imm;
            if (delta == 0) return;
            if (delta > 0 && delta <= 255) {
                fprintf(out, "\taddw sp, #%u\n", (unsigned)delta);
            } else if (delta < 0 && -delta <= 255) {
                fprintf(out, "\tsubw sp, #%u\n", (unsigned)(-delta));
            } else {
                fprintf(out, "\tldw x, sp\n\taddw x, #0x%04x\n\tldw sp, x\n",
                        (unsigned)(uint16_t)(int16_t)delta);
                stm8_cache_kill_x(&ctx->cache);
            }
            return;
        }

        case MI_AVR_PUSH: {
            MPReg s = ins->ops[0].u.preg;
            emit_load_x(ctx, s);
            fputs("\tpushw x\n", out);
            return;
        }

        case MI_AVR_POP: {
            MPReg d = ins->ops[0].u.preg;
            fputs("\tpopw x\n", out);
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
                    fprintf(out, "\tld a, (0x%02x, sp)\n\tld 0x%02x, a\n",
                            (unsigned)(uint8_t)disp, (unsigned)stm8_zp_lo(d));
                    if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    fprintf(out, "\tldw x, (0x%02x, sp)\n", (unsigned)(uint8_t)disp);
                    emit_store_x_opt(ctx, d, ins->aux_id == 1u);
                }
                return;
            }

            if (b != STM8_SP && ctx->cache.reg_sym_ok[bidx]) {
                const char *sym = ctx->cache.reg_sym[bidx];
                int64_t soff = ctx->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    fputs("\tld a, ", out);
                    emit_sym_off(ctx, sym, soff);
                    fprintf(out, "\n\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                    if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    fputs("\tldw x, ", out);
                    emit_sym_off(ctx, sym, soff);
                    fputc('\n', out);
                    emit_store_x_opt(ctx, d, ins->aux_id == 1u);
                }
                return;
            }

            emit_load_x(ctx, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                fprintf(out, "\taddw x, #0x%04x\n", (unsigned)(uint16_t)disp);
                stm8_cache_kill_x(&ctx->cache);
                eff = 0u;
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                if (eff == 0u)        fputs("\tld a, (x)\n", out);
                else if (eff <= 255u) fprintf(out, "\tld a, (0x%02x, x)\n", (unsigned)eff);
                else                  fprintf(out, "\tld a, (0x%04x, x)\n", (unsigned)eff);
                fprintf(out, "\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                if (ins->is_signed) emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (eff == 0u)        fputs("\tldw x, (x)\n", out);
                else if (eff <= 255u) fprintf(out, "\tldw x, (0x%02x, x)\n", (unsigned)eff);
                else                  fprintf(out, "\tldw x, (0x%04x, x)\n", (unsigned)eff);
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
                    fprintf(out, "\tld a, 0x%02x\n\tld (0x%02x, sp), a\n",
                            (unsigned)stm8_zp_lo(s), (unsigned)(uint8_t)disp);
                } else {
                    emit_load_x(ctx, s);
                    fprintf(out, "\tldw (0x%02x, sp), x\n", (unsigned)(uint8_t)disp);
                }
                return;
            }

            if (b != STM8_SP && ctx->cache.reg_sym_ok[bidx]) {
                const char *sym = ctx->cache.reg_sym[bidx];
                int64_t soff = ctx->cache.reg_sym_off[bidx] + (int64_t)disp;
                if (w == 1u) {
                    fprintf(out, "\tld a, 0x%02x\n\tld ", (unsigned)stm8_zp_lo(s));
                    emit_sym_off(ctx, sym, soff);
                    fputs(", a\n", out);
                } else {
                    emit_load_x(ctx, s);
                    fputs("\tldw ", out);
                    emit_sym_off(ctx, sym, soff);
                    fputs(", x\n", out);
                }
                return;
            }

            emit_load_x(ctx, b);
            uint16_t eff = 0u;
            if (disp < 0) {
                fprintf(out, "\taddw x, #0x%04x\n", (unsigned)(uint16_t)disp);
                stm8_cache_kill_x(&ctx->cache);
                eff = 0u;
            } else {
                eff = (uint16_t)disp;
            }
            if (w == 1u) {
                fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_lo(s));
                if (eff == 0u)        fputs("\tld (x), a\n", out);
                else if (eff <= 255u) fprintf(out, "\tld (0x%02x, x), a\n", (unsigned)eff);
                else                  fprintf(out, "\tld (0x%04x, x), a\n", (unsigned)eff);
            } else {
                fprintf(out, "\tldw y, 0x%02x\n", (unsigned)stm8_zp_hi(s));
                if (eff == 0u)        fputs("\tldw (x), y\n", out);
                else if (eff <= 255u) fprintf(out, "\tldw (0x%02x, x), y\n", (unsigned)eff);
                else                  fprintf(out, "\tldw (0x%04x, x), y\n", (unsigned)eff);
            }
            return;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                fprintf(out, "\tld a, 0x%02x\n\tadd a, 0x%02x\n\tld 0x%02x, a\n",
                        (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(b), (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                if (ctx->cache.x_has_reg && ctx->cache.x_reg == b && a != b) {
                    MPReg tmp = a; a = b; b = tmp;
                }
                emit_load_x(ctx, a);
                fprintf(out, "\taddw x, 0x00%02x\n", (unsigned)stm8_zp_hi(b));
                emit_store_x(ctx, d);
            }
            return;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                fprintf(out, "\tld a, 0x%02x\n\tsub a, 0x%02x\n\tld 0x%02x, a\n",
                        (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(b), (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_load_x(ctx, a);
                fprintf(out, "\tsubw x, 0x00%02x\n", (unsigned)stm8_zp_hi(b));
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
                    if (d != a) {
                        fprintf(out, "\tmov 0x%02x, 0x%02x\n",
                                (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_lo(a));
                        stm8_cache_kill_reg(&ctx->cache, d);
                    }
                } else if (d == a && v == 1u) {
                    fprintf(out, "\tinc 0x%02x\n", (unsigned)stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else if (d == a && v == 0xFFu) {
                    fprintf(out, "\tdec 0x%02x\n", (unsigned)stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    fprintf(out, "\tld a, 0x%02x\n\tadd a, #0x%02x\n\tld 0x%02x, a\n",
                            (unsigned)stm8_zp_lo(a), (unsigned)v, (unsigned)stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                }
            } else {
                uint32_t aidx = (uint32_t)a & 15u;
                bool had_sym = (a != STM8_SP) && ctx->cache.reg_sym_ok[aidx];
                const char *sym = ctx->cache.reg_sym[aidx];
                int64_t soff = ctx->cache.reg_sym_off[aidx] + (int64_t)(int16_t)imm;
                emit_load_x(ctx, a);
                if (imm == 1u)           fputs("\tincw x\n", out);
                else if (imm == 2u)      fputs("\tincw x\n\tincw x\n", out);
                else if (imm == 0xFFFFu) fputs("\tdecw x\n", out);
                else if (imm == 0xFFFEu) fputs("\tdecw x\n\tdecw x\n", out);
                else if (imm != 0u)      fprintf(out, "\taddw x, #0x%04x\n", (unsigned)imm);
                emit_store_x(ctx, d);
                if (had_sym && d != STM8_SP) stm8_cache_set_sym(&ctx->cache, d, sym, soff);
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *mn = (ins->op == MI_AVR_AND) ? "and"
                           : (ins->op == MI_AVR_OR)  ? "or" : "xor";
            fprintf(out, "\tld a, 0x%02x\n\t%s a, 0x%02x\n\tld 0x%02x, a\n",
                    (unsigned)stm8_zp_lo(a), mn, (unsigned)stm8_zp_lo(b), (unsigned)stm8_zp_lo(d));
            if (ins->width >= 2u) {
                fprintf(out, "\tld a, 0x%02x\n\t%s a, 0x%02x\n\tld 0x%02x, a\n",
                        (unsigned)stm8_zp_hi(a), mn, (unsigned)stm8_zp_hi(b), (unsigned)stm8_zp_hi(d));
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
                    if (m == 0u)        fprintf(out, "\tclr 0x%02x\n", (unsigned)da[i]);
                    else if (m == 0xFFu) { if (d != a) fprintf(out, "\tmov 0x%02x, 0x%02x\n", (unsigned)da[i], (unsigned)aa[i]); }
                    else                fprintf(out, "\tld a, 0x%02x\n\tand a, #0x%02x\n\tld 0x%02x, a\n",
                                                (unsigned)aa[i], (unsigned)m, (unsigned)da[i]);
                } else if (ins->op == MI_AVR_ORI) {
                    if (m == 0u)        { if (d != a) fprintf(out, "\tmov 0x%02x, 0x%02x\n", (unsigned)da[i], (unsigned)aa[i]); }
                    else if (m == 0xFFu) fprintf(out, "\tmov 0x%02x, #0xff\n", (unsigned)da[i]);
                    else                fprintf(out, "\tld a, 0x%02x\n\tor a, #0x%02x\n\tld 0x%02x, a\n",
                                                (unsigned)aa[i], (unsigned)m, (unsigned)da[i]);
                } else {
                    if (m == 0u)        { if (d != a) fprintf(out, "\tmov 0x%02x, 0x%02x\n", (unsigned)da[i], (unsigned)aa[i]); }
                    else if (m == 0xFFu && d == a) fprintf(out, "\tcpl 0x%02x\n", (unsigned)da[i]);
                    else if (m == 0xFFu) fprintf(out, "\tld a, 0x%02x\n\tcpl a\n\tld 0x%02x, a\n", (unsigned)aa[i], (unsigned)da[i]);
                    else                fprintf(out, "\tld a, 0x%02x\n\txor a, #0x%02x\n\tld 0x%02x, a\n",
                                                (unsigned)aa[i], (unsigned)m, (unsigned)da[i]);
                }
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                fprintf(out, "\tmov 0x%02x, 0x%02x\n",
                        (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_lo(s));
            }
            fprintf(out, "\tclr 0x%02x\n", (unsigned)stm8_zp_hi(d));
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_lo(s));
            if (d != s) fprintf(out, "\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
            emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                fprintf(out, "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tld a, xl\n\tld 0x%02x, a\n",
                        (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(b), (unsigned)stm8_zp_lo(d));
            } else {
                fprintf(out,
                    "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tldw 0x%02x, x\n"
                    "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tld a, xl\n\tadd a, 0x%02x\n\tld 0x%02x, a\n"
                    "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tld a, xl\n\tadd a, 0x%02x\n\tld 0x%02x, a\n"
                    "\tmov 0x%02x, 0x%02x\n",
                    (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(b), (unsigned)STM8_T0,
                    (unsigned)stm8_zp_hi(a), (unsigned)stm8_zp_lo(b), (unsigned)STM8_T0, (unsigned)STM8_T0,
                    (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_hi(b), (unsigned)STM8_T0, (unsigned)stm8_zp_hi(d),
                    (unsigned)stm8_zp_lo(d), (unsigned)STM8_T1);
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg a   = ins->ops[2].u.preg, b   = ins->ops[3].u.preg;
            /* Copy a -> T4:T5, b -> T6:T7; accumulate 32-bit big-endian product in T0:T1:T2:T3. */
            emit_load_x(ctx, a);
            fprintf(out, "\tldw 0x%02x, x\n", (unsigned)STM8_T4);
            emit_load_x(ctx, b);
            fprintf(out, "\tldw 0x%02x, x\n", (unsigned)STM8_T6);
            /* T2:T3 = T5 * T7 (lo * lo), T0:T1 = T4 * T6 (hi * hi) */
            fprintf(out,
                "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tldw 0x%02x, x\n"
                "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n\tldw 0x%02x, x\n",
                (unsigned)STM8_T5, (unsigned)STM8_T7, (unsigned)STM8_T2,
                (unsigned)STM8_T4, (unsigned)STM8_T6, (unsigned)STM8_T0);
            /* Cross 1: T4 * T7 -> add to T1:T2 with carry into T0 */
            fprintf(out,
                "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n"
                "\tld a, xl\n\tadd a, 0x%02x\n\tld 0x%02x, a\n"
                "\tld a, xh\n\tadc a, 0x%02x\n\tld 0x%02x, a\n"
                "\tld a, 0x%02x\n\tadc a, #0\n\tld 0x%02x, a\n",
                (unsigned)STM8_T4, (unsigned)STM8_T7,
                (unsigned)STM8_T2, (unsigned)STM8_T2,
                (unsigned)STM8_T1, (unsigned)STM8_T1,
                (unsigned)STM8_T0, (unsigned)STM8_T0);
            /* Cross 2: T5 * T6 -> add to T1:T2 with carry into T0 */
            fprintf(out,
                "\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tmul x, a\n"
                "\tld a, xl\n\tadd a, 0x%02x\n\tld 0x%02x, a\n"
                "\tld a, xh\n\tadc a, 0x%02x\n\tld 0x%02x, a\n"
                "\tld a, 0x%02x\n\tadc a, #0\n\tld 0x%02x, a\n",
                (unsigned)STM8_T5, (unsigned)STM8_T6,
                (unsigned)STM8_T2, (unsigned)STM8_T2,
                (unsigned)STM8_T1, (unsigned)STM8_T1,
                (unsigned)STM8_T0, (unsigned)STM8_T0);
            if (ins->is_signed) {
                uint32_t l1 = ctx->local_seq++, l2 = ctx->local_seq++;
                fprintf(out,
                    "\ttnz 0x%02x\n\tjrpl %smw_%u\n\tldw x, 0x%02x\n\tsubw x, 0x00%02x\n\tldw 0x%02x, x\n%smw_%u:\n"
                    "\ttnz 0x%02x\n\tjrpl %smw_%u\n\tldw x, 0x%02x\n\tsubw x, 0x00%02x\n\tldw 0x%02x, x\n%smw_%u:\n",
                    (unsigned)STM8_T4, lp, l1, (unsigned)STM8_T0, (unsigned)STM8_T6, (unsigned)STM8_T0, lp, l1,
                    (unsigned)STM8_T6, lp, l2, (unsigned)STM8_T0, (unsigned)STM8_T4, (unsigned)STM8_T0, lp, l2);
            }
            fprintf(out, "\tldw x, 0x%02x\n\tldw 0x%02x, x\n\tldw x, 0x%02x\n\tldw 0x%02x, x\n",
                    (unsigned)STM8_T2, (unsigned)stm8_zp_hi(dlo),
                    (unsigned)STM8_T0, (unsigned)stm8_zp_hi(dhi));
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
                fprintf(out, "\tclr a\n\tld xh, a\n\tld a, 0x%02x\n\tld xl, a\n\tld a, 0x%02x\n\tdiv x, a\n",
                        (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(b));
                if (!is_rem) fputs("\tld a, xl\n", out);
                fprintf(out, "\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_x(&ctx->cache);
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                emit_load_x(ctx, a);
                fprintf(out, "\tldw y, 0x%02x\n\tdivw x, y\n", (unsigned)stm8_zp_hi(b));
                if (is_rem) {
                    fprintf(out, "\tldw 0x%02x, y\n", (unsigned)stm8_zp_hi(d));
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
            const char *op8  = (ins->op == MI_AVR_SHLI) ? "sll"  : (ins->op == MI_AVR_SHRI) ? "srl"  : "sra";
            const char *op16 = (ins->op == MI_AVR_SHLI) ? "sllw" : (ins->op == MI_AVR_SHRI) ? "srlw" : "sraw";
            if (w == 1u) {
                if (s == 0u) {
                    if (d != a) fprintf(out, "\tmov 0x%02x, 0x%02x\n", (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_lo(a));
                } else if (s == 4u && ins->op != MI_AVR_SARI) {
                    fprintf(out, "\tld a, 0x%02x\n\tswap a\n\tand a, #0x%02x\n\tld 0x%02x, a\n",
                            (unsigned)stm8_zp_lo(a), (ins->op == MI_AVR_SHLI) ? 0xF0u : 0x0Fu, (unsigned)stm8_zp_lo(d));
                } else {
                    fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_lo(a));
                    for (uint32_t i = 0u; i < s; ++i) fprintf(out, "\t%s a\n", op8);
                    fprintf(out, "\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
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
                    fprintf(out, "\tmov 0x%02x, 0x%02x\n\tclr 0x%02x\n",
                            (unsigned)stm8_zp_hi(d), (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_lo(d));
                } else if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tmov 0x%02x, 0x%02x\n\tclr 0x%02x\n",
                            (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_hi(a), (unsigned)stm8_zp_hi(d));
                } else {
                    fprintf(out, "\tld a, 0x%02x\n\tld 0x%02x, a\n",
                            (unsigned)stm8_zp_hi(a), (unsigned)stm8_zp_lo(d));
                    emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
                }
                stm8_cache_kill_reg(&ctx->cache, d);
                return;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SHLI) {
                    fprintf(out, "\tld a, 0x%02x\n\trrc a\n\tclr a\n\trrc a\n\tld 0x%02x, a\n\tclr 0x%02x\n",
                            (unsigned)stm8_zp_lo(a), (unsigned)stm8_zp_hi(d), (unsigned)stm8_zp_lo(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else if (ins->op == MI_AVR_SHRI) {
                    fprintf(out, "\tld a, 0x%02x\n\tsll a\n\tclr a\n\trlc a\n\tld 0x%02x, a\n\tclr 0x%02x\n",
                            (unsigned)stm8_zp_hi(a), (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_hi(d));
                    stm8_cache_kill_reg(&ctx->cache, d);
                } else {
                    uint32_t lpos = ctx->local_seq++;
                    fprintf(out, "\tclrw x\n\ttnz 0x%02x\n\tjrpl %ss15_%u\n\tdecw x\n%ss15_%u:\n",
                            (unsigned)stm8_zp_hi(a), lp, lpos, lp, lpos);
                    emit_store_x(ctx, d);
                }
                return;
            }
            if (s < 8u) {
                emit_load_x(ctx, a);
                for (uint32_t i = 0u; i < s; ++i) fprintf(out, "\t%s x\n", op16);
                emit_store_x(ctx, d);
                return;
            }
            /* s in 9..14: byte shift + (s - 8) shifts on A */
            if (ins->op == MI_AVR_SHLI) {
                fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_lo(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) fputs("\tsll a\n", out);
                fprintf(out, "\tld 0x%02x, a\n\tclr 0x%02x\n",
                        (unsigned)stm8_zp_hi(d), (unsigned)stm8_zp_lo(d));
            } else if (ins->op == MI_AVR_SHRI) {
                fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) fputs("\tsrl a\n", out);
                fprintf(out, "\tld 0x%02x, a\n\tclr 0x%02x\n",
                        (unsigned)stm8_zp_lo(d), (unsigned)stm8_zp_hi(d));
            } else {
                fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_hi(a));
                for (uint32_t i = 0u; i < s - 8u; ++i) fputs("\tsra a\n", out);
                fprintf(out, "\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                emit_sext_a_to_hi(ctx, stm8_zp_hi(d));
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint32_t lloop = ctx->local_seq++, ldone = ctx->local_seq++;
            if (ins->width == 1u) {
                const char *op8 = (ins->op == MI_AVR_SHL) ? "sll" : (ins->op == MI_AVR_SHR) ? "srl" : "sra";
                fprintf(out,
                    "\tld a, 0x%02x\n\tand a, #7\n\tld 0x%02x, a\n\tld a, 0x%02x\n"
                    "\ttnz 0x%02x\n\tjreq %ssh_%u\n%ssh_%u:\n\t%s a\n\tdec 0x%02x\n\tjrne %ssh_%u\n%ssh_%u:\n\tld 0x%02x, a\n",
                    (unsigned)stm8_zp_lo(b), (unsigned)STM8_T0, (unsigned)stm8_zp_lo(a),
                    (unsigned)STM8_T0, lp, ldone, lp, lloop, op8, (unsigned)STM8_T0, lp, lloop,
                    lp, ldone, (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                const char *op16 = (ins->op == MI_AVR_SHL) ? "sllw" : (ins->op == MI_AVR_SHR) ? "srlw" : "sraw";
                fprintf(out, "\tld a, 0x%02x\n\tand a, #15\n", (unsigned)stm8_zp_lo(b));
                emit_load_x(ctx, a);
                fprintf(out,
                    "\ttnz a\n\tjreq %ssh_%u\n%ssh_%u:\n\t%s x\n\tdec a\n\tjrne %ssh_%u\n%ssh_%u:\n",
                    lp, ldone, lp, lloop, op16, lp, lloop, lp, ldone);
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
                uint32_t lskip = ctx->local_seq++;
                fprintf(out, "\tclr 0x%02x\n", (unsigned)stm8_zp_lo(d));
                MCond cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[2], orig_cc);
                MCond inv = pir_asm_invert_cond(cc);
                fprintf(out, "\t%s %scs_%u\n\tinc 0x%02x\n%scs_%u:\n",
                        stm8_jr_mnem(inv), lp, lskip,
                        (unsigned)stm8_zp_lo(d), lp, lskip);
            } else {
                MCond cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[2], orig_cc);
                if (cc == MCOND_CC) {
                    fprintf(out, "\tclr a\n\trlc a\n\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                } else if (cc == MCOND_CS) {
                    fprintf(out, "\tccf\n\tclr a\n\trlc a\n\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                } else {
                    uint32_t ltrue = ctx->local_seq++, ldone = ctx->local_seq++;
                    fprintf(out, "\t%s %scs_%u\n\tclr a\n\tjra %scs_%u\n%scs_%u:\n\tld a, #1\n%scs_%u:\n\tld 0x%02x, a\n",
                            stm8_jr_mnem(cc), lp, ltrue, lp, ldone, lp, ltrue, lp, ldone, (unsigned)stm8_zp_lo(d));
                }
            }
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            uint32_t lf = ctx->local_seq++, ld = ctx->local_seq++;
            fprintf(out, "\ttnz 0x%02x\n\tjreq %ssl_%u\n", (unsigned)stm8_zp_lo(cond), lp, lf);
            if (ins->width == 1u) {
                fprintf(out, "\tld a, 0x%02x\n\tjra %ssl_%u\n%ssl_%u:\n\tld a, 0x%02x\n%ssl_%u:\n\tld 0x%02x, a\n",
                        (unsigned)stm8_zp_lo(tv), lp, ld, lp, lf, (unsigned)stm8_zp_lo(fv), lp, ld, (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                fprintf(out, "\tldw x, 0x%02x\n\tjra %ssl_%u\n%ssl_%u:\n\tldw x, 0x%02x\n%ssl_%u:\n",
                        (unsigned)stm8_zp_hi(tv), lp, ld, lp, lf, (unsigned)stm8_zp_hi(fv), lp, ld);
                emit_store_x(ctx, d);
            }
            return;
        }

        case MI_AVR_JMP: {
            uint32_t dst_b = redir_blk(ctx, ins->ops[0].u.block_id);
            if (stm8_can_short_br(ctx, dst_b)) {
                fprintf(out, "\tjra %sBB%u_%u\n", lp, fn_idx, dst_b);
            } else {
                fprintf(out, "\tjp %sBB%u_%u\n", lp, fn_idx, dst_b);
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
                fprintf(out, "\ttnz 0x%02x\n", (unsigned)stm8_zp_lo(r));
            } else {
                emit_load_x(ctx, r);
                fputs("\ttnzw x\n", out);
            }
            emit_cond_br_blk(ctx, cc, fn_idx, dst_b);
            return;
        }

        case MI_AVR_BR_CMP: {
            MPReg lhs = ins->ops[0].u.preg;
            MCond cc  = ins->ops[2].u.cond;
            uint32_t dst_b = invert_br ? inv_tgt : redir_blk(ctx, ins->ops[3].u.block_id);
            if (invert_br) cc = pir_asm_invert_cond(cc);
            cc = emit_cmp(ctx, ins->width, lhs, &ins->ops[1], cc);
            emit_cond_br_blk(ctx, cc, fn_idx, dst_b);
            return;
        }

        case MI_AVR_CALL: {
            fputs("\tcall ", out);
            emit_sym(ctx, ins->ops[0].u.sym.name);
            fputc('\n', out);
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            emit_load_x(ctx, fn_r);
            fputs("\tcall (x)\n", out);
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx_r   = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            uint32_t lgo = ctx->local_seq++;
            emit_load_x(ctx, idx_r);
            fprintf(out,
                "\tcpw x, #%u\n\tjrult %ssw_%u\n\tjp %sBB%u_%u\n%ssw_%u:\n"
                "\tsllw x\n\tldw x, (%sJT_%u_%u, x)\n\tjp (x)\n",
                (unsigned)jt->num_entries, lp, lgo, lp, fn_idx, def_b, lp, lgo,
                lp, fn_idx, jtid);
            stm8_cache_reset(&ctx->cache);
            return;
        }

        case MI_AVR_RET:
            fputs("\tret\n", out);
            stm8_cache_reset(&ctx->cache);
            return;

        case MI_AVR_TRAP:
            fputs("\tcall __pir_stm8_trap\n", out);
            stm8_cache_reset(&ctx->cache);
            return;

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            fputs("\tpush cc\n\tsim\n", out);
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                fprintf(out, "\tld a, (x)\n\tld 0x%02x, a\n", (unsigned)stm8_zp_lo(d));
                stm8_cache_kill_reg(&ctx->cache, d);
            } else {
                fputs("\tldw x, (x)\n", out);
                emit_store_x(ctx, d);
            }
            fputs("\tpop cc\n", out);
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg s = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            fputs("\tpush cc\n\tsim\n", out);
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                fprintf(out, "\tld a, 0x%02x\n\tld (x), a\n", (unsigned)stm8_zp_lo(s));
            } else {
                fprintf(out, "\tldw y, 0x%02x\n\tldw (x), y\n", (unsigned)stm8_zp_hi(s));
            }
            fputs("\tpop cc\n", out);
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            fputs("\tpush cc\n\tsim\n", out);
            emit_load_x(ctx, p);
            fprintf(out, "\tldw 0x%02x, x\n", (unsigned)STM8_T0);
            if (ins->width == 1u) {
                fprintf(out, "\tld a, (x)\n\tld 0x%02x, a\n", (unsigned)STM8_T3);
                switch (rop) {
                    case PIR_RMW_XCHG: fprintf(out, "\tld a, 0x%02x\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_ADD:  fprintf(out, "\tadd a, 0x%02x\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub a, 0x%02x\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand a, 0x%02x\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor a, 0x%02x\n",  (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor a, 0x%02x\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_NAND: fprintf(out, "\tand a, 0x%02x\n\tcpl a\n", (unsigned)stm8_zp_lo(v)); break;
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        uint32_t lk = ctx->local_seq++;
                        fprintf(out, "\tcp a, 0x%02x\n\t%s %srm_%u\n\tld a, 0x%02x\n%srm_%u:\n",
                                (unsigned)stm8_zp_lo(v), stm8_jr_mnem(keep), lp, lk,
                                (unsigned)stm8_zp_lo(v), lp, lk);
                        break;
                    }
                }
                fprintf(out, "\tldw x, 0x%02x\n\tld (x), a\n\tmov 0x%02x, 0x%02x\n\tpop cc\n",
                        (unsigned)STM8_T0, (unsigned)stm8_zp_lo(d), (unsigned)STM8_T3);
            } else {
                fprintf(out, "\tldw x, (x)\n\tldw 0x%02x, x\n", (unsigned)STM8_T2);
                switch (rop) {
                    case PIR_RMW_XCHG:
                        fprintf(out, "\tldw x, 0x%02x\n", (unsigned)stm8_zp_hi(v));
                        break;
                    case PIR_RMW_ADD:
                        fprintf(out, "\taddw x, 0x00%02x\n", (unsigned)stm8_zp_hi(v));
                        break;
                    case PIR_RMW_SUB:
                        fprintf(out, "\tsubw x, 0x00%02x\n", (unsigned)stm8_zp_hi(v));
                        break;
                    case PIR_RMW_AND:
                    case PIR_RMW_OR:
                    case PIR_RMW_XOR:
                    case PIR_RMW_NAND: {
                        const char *mn = (rop == PIR_RMW_OR) ? "or" : (rop == PIR_RMW_XOR) ? "xor" : "and";
                        const char *cp = (rop == PIR_RMW_NAND) ? "\tcpl a\n" : "";
                        fprintf(out,
                            "\tld a, 0x%02x\n\t%s a, 0x%02x\n%s\tld 0x%02x, a\n"
                            "\tld a, 0x%02x\n\t%s a, 0x%02x\n%s\tld 0x%02x, a\n\tldw x, 0x%02x\n",
                            (unsigned)STM8_T3, mn, (unsigned)stm8_zp_lo(v), cp, (unsigned)STM8_T5,
                            (unsigned)STM8_T2, mn, (unsigned)stm8_zp_hi(v), cp, (unsigned)STM8_T4,
                            (unsigned)STM8_T4);
                        break;
                    }
                    case PIR_RMW_MIN_S:
                    case PIR_RMW_MAX_S:
                    case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_U: {
                        MCond keep = (rop == PIR_RMW_MIN_S) ? MCOND_LE
                                   : (rop == PIR_RMW_MAX_S) ? MCOND_GE
                                   : (rop == PIR_RMW_MIN_U) ? MCOND_LS : MCOND_CS;
                        uint32_t lk = ctx->local_seq++;
                        fprintf(out, "\tcpw x, 0x%02x\n\t%s %srm_%u\n\tldw x, 0x%02x\n%srm_%u:\n",
                                (unsigned)stm8_zp_hi(v), stm8_jr_mnem(keep), lp, lk,
                                (unsigned)stm8_zp_hi(v), lp, lk);
                        break;
                    }
                }
                fprintf(out,
                    "\tldw y, x\n\tldw x, 0x%02x\n\tldw (x), y\n"
                    "\tldw x, 0x%02x\n\tldw 0x%02x, x\n\tpop cc\n",
                    (unsigned)STM8_T0, (unsigned)STM8_T2, (unsigned)stm8_zp_hi(d));
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t lf = ctx->local_seq++, ld = ctx->local_seq++;
            fputs("\tpush cc\n\tsim\n", out);
            emit_load_x(ctx, p);
            if (ins->width == 1u) {
                fprintf(out,
                    "\tld a, (x)\n\tld 0x%02x, a\n\tcp a, 0x%02x\n\tjrne %scas_%u\n"
                    "\tld a, 0x%02x\n\tld (x), a\n\tld a, #1\n\tjra %scas_%u\n"
                    "%scas_%u:\n\tclr a\n%scas_%u:\n\tld 0x%02x, a\n\tpop cc\n",
                    (unsigned)stm8_zp_lo(d_old), (unsigned)stm8_zp_lo(exp), lp, lf,
                    (unsigned)stm8_zp_lo(des), lp, ld,
                    lp, lf, lp, ld, (unsigned)stm8_zp_lo(d_ok));
            } else {
                fprintf(out,
                    "\tldw 0x%02x, x\n\tldw x, (x)\n\tldw 0x%02x, x\n\tcpw x, 0x%02x\n\tjrne %scas_%u\n"
                    "\tldw x, 0x%02x\n\tldw y, 0x%02x\n\tldw (x), y\n\tld a, #1\n\tjra %scas_%u\n"
                    "%scas_%u:\n\tclr a\n%scas_%u:\n\tld 0x%02x, a\n\tpop cc\n",
                    (unsigned)STM8_T0, (unsigned)stm8_zp_hi(d_old), (unsigned)stm8_zp_hi(exp), lp, lf,
                    (unsigned)STM8_T0, (unsigned)stm8_zp_hi(des), lp, ld,
                    lp, lf, lp, ld, (unsigned)stm8_zp_lo(d_ok));
            }
            stm8_cache_kill_x(&ctx->cache);
            stm8_cache_kill_reg(&ctx->cache, d_old);
            stm8_cache_kill_reg(&ctx->cache, d_ok);
            return;
        }

        default:
            pir_asm_unexpected_op("stm8", ins->op);
            ctx->asm_err = true;
            return;
    }
}

static bool stm8_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8AsmCtx *ctx = (Stm8AsmCtx *)em->ctx;
    (void)target;
    fputs("; Generated by pirc for STMicroelectronics STM8 (stm8-unknown-elf)\n", ctx->base.out);
    pir_asm_emit_dwarf_files(ctx->base.out, mod);
    return true;
}

static bool stm8_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Stm8AsmCtx *ctx = (Stm8AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;

    pir_asm_emit_func_prologue(out, mod, target, mf, 0u, "@", stm8_needs_sym_quote);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_off) abort();
    uint32_t cur = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_off[b] = cur;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur += stm8_est_inst_bytes(&blk->insts.data[j]);
        }
    }
    blk_off[nb]  = cur;
    ctx->blk_off = blk_off;

    PirDwarfLocState dloc = {0};
    ctx->asm_err = false;

    for (uint32_t b = 0u; b < nb && !ctx->asm_err; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        stm8_cache_reset(&ctx->cache);
        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);

        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip && blk_skip[next_b]) next_b++;
        const MBlock *blk = &mf->blocks.data[b];
        Stm8TailPlan tp = stm8_plan_block_tail(blk, blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len && !ctx->asm_err; ++j) {
            if (tp.skip_last_jmp && j == tp.last_idx) continue;
            const MInst *ins = &blk->insts.data[j];
            if (ins->op != MI_NOP) {
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dloc, ins->loc_idx);
            }
            bool inv = (tp.invert_br && j == tp.prev_idx);
            stm8_asm_emit_inst(ctx, mf, ins, inv, tp.inv_tgt_blk);
        }
    }

    /* Emit function-local switch jump tables right after function body in Flash .text. */
    for (uint32_t t = 0u; t < mf->jtables.len; ++t) {
        const MJTable *jt = &mf->jtables.data[t];
        fprintf(out, "%sJT_%u_%u:\n", lp, mf->fn_index, t);
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = redir_blk(ctx, jt->targets[e]);
            fprintf(out, "\t.word %sBB%u_%u\n", lp, mf->fn_index, tb);
        }
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, stm8_needs_sym_quote);

    ctx->blk_redir = NULL;
    ctx->blk_off   = NULL;
    free(blk_off);
    free(blk_redir);
    free(blk_skip);
    return !ctx->asm_err;
}

static bool stm8_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8AsmCtx *ctx = (Stm8AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->base.out, mod, target, stm8_needs_sym_quote);
}

static bool stm8_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Stm8AsmCtx *ctx = (Stm8AsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->base.out, mod, target);
}

void pir_stm8_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Stm8AsmCtx *ctx = (Stm8AsmCtx *)calloc(1u, sizeof(Stm8AsmCtx));
    if (!ctx) abort();
    ctx->base.out    = out;
    ctx->base.target = target;
    em->ctx                = ctx;
    em->emit_module_header = stm8_emit_header;
    em->emit_function      = stm8_emit_func;
    em->emit_globals       = stm8_emit_globals;
    em->emit_module_footer = stm8_emit_footer;
}

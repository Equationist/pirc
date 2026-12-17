/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Zilog Z80 (z80-unknown-elf) Direct ELF32 Little-Endian Binary Encoder.
 *
 * Implements Z80LowSink to encode exact Zilog Z80 machine code directly into
 * PirObj (ELF32 LE, EM_Z80=220, SHT_RELA, R_Z80_16=4), sharing 100% of MIR
 * lowering logic with z80_asm.c.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/z80/z80_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R_Z80_16 4u

typedef enum {
    Z80_FIX_REL8_BLK = 0, /* 8-bit signed PC-rel offset byte to target_b */
    Z80_FIX_REL8_LOC,     /* 8-bit signed PC-rel offset byte to local lid */
    Z80_FIX_ABS16_BLK,    /* 16-bit LE R_Z80_16 -> .Lfn<idx> + (blk_off[target_b] - fn_start) */
    Z80_FIX_ABS16_LOC     /* 16-bit LE R_Z80_16 -> .Lfn<idx> + (loc_off[lid] - fn_start) */
} Z80FixKind;

typedef struct {
    Z80FixKind kind;
    uint64_t   pos;
    uint32_t   target;
} Z80Fixup;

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

    /* Jump table symbol indices for current function */
    uint32_t            *jtab_syms;
    uint32_t             jtab_count;

    /* Intra-function local label positions */
    uint64_t            *loc_off;
    uint8_t             *loc_def;
    uint32_t             loc_len;
    uint32_t             loc_cap;

    /* Block & local branch fixups */
    Z80Fixup            *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} Z80EncCtx;

static uint64_t cur_pos(const Z80EncCtx *c) {
    return c->obj->secs[c->cur_sec].len;
}

static void emit_u8(Z80EncCtx *c, uint8_t b) {
    pir_obj_emit_u8(c->obj, c->cur_sec, b);
}

static void emit_u16_le(Z80EncCtx *c, uint16_t v) {
    pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(v & 0xFFu));
    pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(v >> 8u));
}

static void patch_u8(Z80EncCtx *c, uint64_t pos, uint8_t b) {
    c->obj->secs[c->cur_sec].data[pos] = b;
}

static void add_fixup(Z80EncCtx *c, Z80FixKind kind, uint64_t pos, uint32_t target) {
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        Z80Fixup *nf = (Z80Fixup *)realloc(c->fixups, (size_t)nc * sizeof(Z80Fixup));
        if (!nf) abort();
        c->fixups  = nf;
        c->fix_cap = nc;
    }
    Z80Fixup *fx = &c->fixups[c->fix_len++];
    fx->kind   = kind;
    fx->pos    = pos;
    fx->target = target;
}

static PirObjSymBind z80_bind(PirLinkage lk) {
    if (lk == PIR_LINK_EXPORT) return PIR_SYM_GLOBAL;
    if (lk == PIR_LINK_WEAK)   return PIR_SYM_WEAK;
    return PIR_SYM_LOCAL;
}

/* ---- Z80LowSink Binary Implementations ---- */

static void enc_ld_r_r(void *v, Z80Reg8 d, Z80Reg8 s) {
    emit_u8((Z80EncCtx *)v, (uint8_t)(0x40u | (((unsigned)d & 7u) << 3u) | ((unsigned)s & 7u)));
}
static void enc_ld_r_n(void *v, Z80Reg8 d, uint8_t n) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, (uint8_t)(0x06u | (((unsigned)d & 7u) << 3u)));
    emit_u8(c, n);
}
static void enc_ld_a_mem(void *v, uint16_t addr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0x3Au);
    emit_u16_le(c, addr);
}
static void enc_ld_mem_a(void *v, uint16_t addr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0x32u);
    emit_u16_le(c, addr);
}
static void enc_ld_a_ind_rr(void *v, Z80Reg16 rr) {
    emit_u8((Z80EncCtx *)v, (rr == Z80_RR_DE) ? 0x1Au : 0x0Au);
}
static void enc_ld_ind_rr_a(void *v, Z80Reg16 rr) {
    emit_u8((Z80EncCtx *)v, (rr == Z80_RR_DE) ? 0x12u : 0x02u);
}
static void enc_ld_r_idx(void *v, bool is_iy, Z80Reg8 d, int8_t disp) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, is_iy ? 0xFDu : 0xDDu);
    emit_u8(c, (uint8_t)(0x46u | (((unsigned)d & 7u) << 3u)));
    emit_u8(c, (uint8_t)disp);
}
static void enc_ld_idx_r(void *v, bool is_iy, int8_t disp, Z80Reg8 src) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, is_iy ? 0xFDu : 0xDDu);
    emit_u8(c, (uint8_t)(0x70u | ((unsigned)src & 7u)));
    emit_u8(c, (uint8_t)disp);
}
static void enc_alu_a_r(void *v, Z80AluOp op, Z80Reg8 r) {
    emit_u8((Z80EncCtx *)v, (uint8_t)(0x80u | (((unsigned)op & 7u) << 3u) | ((unsigned)r & 7u)));
}
static void enc_alu_a_n(void *v, Z80AluOp op, uint8_t n) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, (uint8_t)(0xC6u | (((unsigned)op & 7u) << 3u)));
    emit_u8(c, n);
}
static void enc_inc_r(void *v, Z80Reg8 r) {
    emit_u8((Z80EncCtx *)v, (uint8_t)(0x04u | (((unsigned)r & 7u) << 3u)));
}
static void enc_dec_r(void *v, Z80Reg8 r) {
    emit_u8((Z80EncCtx *)v, (uint8_t)(0x05u | (((unsigned)r & 7u) << 3u)));
}
static void enc_misc_a(void *v, Z80MiscOp op) {
    emit_u8((Z80EncCtx *)v, (uint8_t)op);
}
static void enc_cb_r(void *v, Z80CbOp op, Z80Reg8 r) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xCBu);
    emit_u8(c, (uint8_t)((((unsigned)op & 7u) << 3u) | ((unsigned)r & 7u)));
}
static void enc_bit_r(void *v, uint8_t bit, Z80Reg8 r) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xCBu);
    emit_u8(c, (uint8_t)(0x40u | (((unsigned)bit & 7u) << 3u) | ((unsigned)r & 7u)));
}
static void enc_ld_rr_nn(void *v, Z80Reg16 rr, uint16_t nn) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x21u);
    } else {
        emit_u8(c, (uint8_t)(0x01u | (((unsigned)rr & 3u) << 4u)));
    }
    emit_u16_le(c, nn);
}
static void enc_ld_rr_sym(void *v, Z80Reg16 rr, const char *sym, int64_t off) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x21u);
    } else {
        emit_u8(c, (uint8_t)(0x01u | (((unsigned)rr & 3u) << 4u)));
    }
    uint64_t pos = cur_pos(c);
    emit_u16_le(c, 0u);
    uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, sym, false);
    pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_Z80_16, off);
}
static void enc_ld_rr_jtab(void *v, Z80Reg16 rr, uint32_t jtid) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, (uint8_t)(0x01u | (((unsigned)rr & 3u) << 4u)));
    uint64_t pos = cur_pos(c);
    emit_u16_le(c, 0u);
    pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, c->jtab_syms[jtid], R_Z80_16, 0);
}
static void enc_ld_rr_mem(void *v, Z80Reg16 rr, uint16_t addr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_HL) {
        emit_u8(c, 0x2Au);
    } else if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x2Au);
    } else {
        emit_u8(c, 0xEDu);
        emit_u8(c, (uint8_t)(0x4Bu | (((unsigned)rr & 3u) << 4u)));
    }
    emit_u16_le(c, addr);
}
static void enc_ld_mem_rr(void *v, uint16_t addr, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_HL) {
        emit_u8(c, 0x22u);
    } else if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x22u);
    } else {
        emit_u8(c, 0xEDu);
        emit_u8(c, (uint8_t)(0x43u | (((unsigned)rr & 3u) << 4u)));
    }
    emit_u16_le(c, addr);
}
static void enc_add_hl_rr(void *v, Z80Reg16 rr) {
    emit_u8((Z80EncCtx *)v, (uint8_t)(0x09u | (((unsigned)rr & 3u) << 4u)));
}
static void enc_sbc_hl_rr(void *v, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xEDu);
    emit_u8(c, (uint8_t)(0x42u | (((unsigned)rr & 3u) << 4u)));
}
static void enc_add_ix_sp(void *v) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xDDu);
    emit_u8(c, 0x39u);
}
static void enc_inc_rr(void *v, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x23u);
    } else {
        emit_u8(c, (uint8_t)(0x03u | (((unsigned)rr & 3u) << 4u)));
    }
}
static void enc_dec_rr(void *v, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0x2Bu);
    } else {
        emit_u8(c, (uint8_t)(0x0Bu | (((unsigned)rr & 3u) << 4u)));
    }
}
static void enc_push_rr(void *v, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0xE5u);
    } else {
        unsigned qq = (rr == Z80_RR_AF) ? 3u : ((unsigned)rr & 3u);
        emit_u8(c, (uint8_t)(0xC5u | (qq << 4u)));
    }
}
static void enc_pop_rr(void *v, Z80Reg16 rr) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (rr == Z80_RR_IX || rr == Z80_RR_IY) {
        emit_u8(c, (rr == Z80_RR_IY) ? 0xFDu : 0xDDu);
        emit_u8(c, 0xE1u);
    } else {
        unsigned qq = (rr == Z80_RR_AF) ? 3u : ((unsigned)rr & 3u);
        emit_u8(c, (uint8_t)(0xC1u | (qq << 4u)));
    }
}
static void enc_ex_de_hl(void *v) { emit_u8((Z80EncCtx *)v, 0xEBu); }
static void enc_ld_sp_hl(void *v) { emit_u8((Z80EncCtx *)v, 0xF9u); }
static void enc_ld_sp_ix(void *v) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xDDu);
    emit_u8(c, 0xF9u);
}

static uint8_t jr_opcode(Z80Cond cc) {
    switch (cc) {
        case Z80_CC_NZ: return 0x20u;
        case Z80_CC_Z:  return 0x28u;
        case Z80_CC_NC: return 0x30u;
        case Z80_CC_C:  return 0x38u;
        case Z80_CC_AL:
        case Z80_CC_PO:
        case Z80_CC_PE:
        case Z80_CC_P:
        case Z80_CC_M:
            return 0x18u;
    }
    return 0x18u;
}

static bool enc_can_jr(const Z80EncCtx *c, Z80Cond cc, uint32_t target_b) {
    if (c->force_long_br) return false;
    if (cc != Z80_CC_AL && cc != Z80_CC_NZ && cc != Z80_CC_Z &&
        cc != Z80_CC_NC && cc != Z80_CC_C) {
        return false;
    }
    if (!c->blk_est_off) return false;
    int64_t from = (int64_t)c->blk_est_off[c->cur_blk + 1u];
    int64_t to   = (int64_t)c->blk_est_off[target_b];
    int64_t diff = to - from;
    return diff >= -100 && diff <= 100;
}

static void enc_br_blk(void *v, Z80Cond cc, uint32_t target_b) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (enc_can_jr(c, cc, target_b)) {
        emit_u8(c, jr_opcode(cc));
        uint64_t pos = cur_pos(c);
        emit_u8(c, 0u);
        add_fixup(c, Z80_FIX_REL8_BLK, pos, target_b);
        return;
    }
    if (cc == Z80_CC_AL) {
        emit_u8(c, 0xC3u);
    } else {
        emit_u8(c, (uint8_t)(0xC2u | (((unsigned)cc & 7u) << 3u)));
    }
    uint64_t pos = cur_pos(c);
    emit_u16_le(c, 0u);
    add_fixup(c, Z80_FIX_ABS16_BLK, pos, target_b);
}

static void enc_call_sym(void *v, const char *sym) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xCDu);
    uint64_t pos = cur_pos(c);
    emit_u16_le(c, 0u);
    uint32_t sym_idx = pir_obj_find_or_add_sym(c->obj, sym, false);
    pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym_idx, R_Z80_16, 0);
}
static void enc_jp_hl(void *v)  { emit_u8((Z80EncCtx *)v, 0xE9u); }
static void enc_ret(void *v)    { emit_u8((Z80EncCtx *)v, 0xC9u); }
static void enc_halt(void *v)   { emit_u8((Z80EncCtx *)v, 0x76u); }
static void enc_di(void *v)     { emit_u8((Z80EncCtx *)v, 0xF3u); }
static void enc_ei(void *v)     { emit_u8((Z80EncCtx *)v, 0xFBu); }
static void enc_ld_a_i(void *v) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, 0xEDu);
    emit_u8(c, 0x57u);
}

static uint32_t enc_alloc_local(void *v) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (c->loc_len == c->loc_cap) {
        uint32_t nc = c->loc_cap ? c->loc_cap * 2u : 64u;
        uint64_t *no = (uint64_t *)realloc(c->loc_off, (size_t)nc * sizeof(uint64_t));
        uint8_t  *nd = (uint8_t *)realloc(c->loc_def, (size_t)nc * sizeof(uint8_t));
        if (!no || !nd) abort();
        c->loc_off = no;
        c->loc_def = nd;
        c->loc_cap = nc;
    }
    uint32_t id = c->loc_len++;
    c->loc_off[id] = 0u;
    c->loc_def[id] = 0u;
    return id;
}

static void enc_def_local(void *v, uint32_t lid) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    c->loc_off[lid] = cur_pos(c);
    c->loc_def[lid] = 1u;
}

static void enc_jr_local(void *v, Z80Cond cc, uint32_t lid) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    emit_u8(c, jr_opcode(cc));
    uint64_t pos = cur_pos(c);
    emit_u8(c, 0u);
    add_fixup(c, Z80_FIX_REL8_LOC, pos, lid);
}

static void enc_jp_local(void *v, Z80Cond cc, uint32_t lid) {
    Z80EncCtx *c = (Z80EncCtx *)v;
    if (cc == Z80_CC_AL) emit_u8(c, 0xC3u);
    else                 emit_u8(c, (uint8_t)(0xC2u | (((unsigned)cc & 7u) << 3u)));
    uint64_t pos = cur_pos(c);
    emit_u16_le(c, 0u);
    add_fixup(c, Z80_FIX_ABS16_LOC, pos, lid);
}

static Z80LowSink make_enc_sink(Z80EncCtx *ctx) {
    Z80LowSink s;
    memset(&s, 0, sizeof(s));
    s.ctx         = ctx;
    s.ld_r_r      = enc_ld_r_r;
    s.ld_r_n      = enc_ld_r_n;
    s.ld_a_mem    = enc_ld_a_mem;
    s.ld_mem_a    = enc_ld_mem_a;
    s.ld_a_ind_rr = enc_ld_a_ind_rr;
    s.ld_ind_rr_a = enc_ld_ind_rr_a;
    s.ld_r_idx    = enc_ld_r_idx;
    s.ld_idx_r    = enc_ld_idx_r;
    s.alu_a_r     = enc_alu_a_r;
    s.alu_a_n     = enc_alu_a_n;
    s.inc_r       = enc_inc_r;
    s.dec_r       = enc_dec_r;
    s.misc_a      = enc_misc_a;
    s.cb_r        = enc_cb_r;
    s.bit_r       = enc_bit_r;
    s.ld_rr_nn    = enc_ld_rr_nn;
    s.ld_rr_sym   = enc_ld_rr_sym;
    s.ld_rr_jtab  = enc_ld_rr_jtab;
    s.ld_rr_mem   = enc_ld_rr_mem;
    s.ld_mem_rr   = enc_ld_mem_rr;
    s.add_hl_rr   = enc_add_hl_rr;
    s.sbc_hl_rr   = enc_sbc_hl_rr;
    s.add_ix_sp   = enc_add_ix_sp;
    s.inc_rr      = enc_inc_rr;
    s.dec_rr      = enc_dec_rr;
    s.push_rr     = enc_push_rr;
    s.pop_rr      = enc_pop_rr;
    s.ex_de_hl    = enc_ex_de_hl;
    s.ld_sp_hl    = enc_ld_sp_hl;
    s.ld_sp_ix    = enc_ld_sp_ix;
    s.br_blk      = enc_br_blk;
    s.call_sym    = enc_call_sym;
    s.jp_hl       = enc_jp_hl;
    s.ret         = enc_ret;
    s.halt        = enc_halt;
    s.di          = enc_di;
    s.ei          = enc_ei;
    s.ld_a_i      = enc_ld_a_i;
    s.alloc_local = enc_alloc_local;
    s.def_local   = enc_def_local;
    s.jr_local    = enc_jr_local;
    s.jp_local    = enc_jp_local;
    return s;
}

static bool z80_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)em; (void)mod; (void)target;
    return true;
}

static bool z80_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Z80EncCtx *ctx = (Z80EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb = mf->blocks.len;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
        if (ctx->obj->secs[ctx->cur_sec].len == 0u) {
            ctx->obj->secs[ctx->cur_sec].align = 1u;
        }
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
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
            est_cur += z80_est_inst_bytes(&blk->insts.data[j]);
        }
    }
    blk_est_off[nb]  = est_cur;
    ctx->blk_est_off = blk_est_off;

    /* Pre-create .rodata jump table symbols so MI_AVR_SWITCH_TBL can reference them. */
    ctx->jtab_count = mf->jtables.len;
    ctx->jtab_syms  = ctx->jtab_count ? (uint32_t *)calloc(ctx->jtab_count, sizeof(uint32_t)) : NULL;
    uint32_t ro_sec = 0u;
    if (ctx->jtab_count > 0u) {
        if (!ctx->jtab_syms) abort();
        ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
        for (uint32_t jt = 0u; jt < ctx->jtab_count; ++jt) {
            char jname[64];
            snprintf(jname, sizeof(jname), ".Ljtab_%u_%u", mf->fn_index, jt);
            ctx->jtab_syms[jt] = pir_obj_find_or_add_sym(ctx->obj, jname, true);
        }
    }

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 1u);
    uint64_t fn_start = cur_pos(ctx);
    ctx->fn_start     = fn_start;
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, z80_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!actual_blk_off) abort();

    Z80LowSink sink = make_enc_sink(ctx);
    bool ok = false;

    for (uint32_t rlvl = 0u; rlvl < 2u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len       = 0u;
        ctx->loc_len       = 0u;
        ctx->force_long_br = (rlvl > 0u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        bool pass_ok = true;
        for (uint32_t b = 0u; b < nb && pass_ok; ++b) {
            actual_blk_off[b] = cur_pos(ctx);
            if (blk_skip && blk_skip[b]) continue;
            ctx->cur_blk = b;
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_skip && blk_skip[next_b]) next_b++;

            const MBlock *blk = &mf->blocks.data[b];
            Z80TailPlan tp = z80_plan_block_tail(blk, blk_redir, next_b, nb);

            for (uint32_t j = 0u; j < blk->insts.len && pass_ok; ++j) {
                if (tp.skip_last_jmp && j == tp.last_idx) continue;
                bool inv = (tp.invert_br && j == tp.prev_idx);
                if (!pir_z80_emit_mir_inst(&sink, mf, blk_redir, &blk->insts.data[j],
                                           inv, tp.inv_tgt_blk)) {
                    pass_ok = false;
                }
            }
        }
        actual_blk_off[nb] = cur_pos(ctx);
        if (!pass_ok) {
            ok = false;
            break;
        }

        bool rel8_overflow = false;
        bool need_anchor   = (ctx->jtab_count > 0u);
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const Z80Fixup *fx = &ctx->fixups[fi];
            if (fx->kind == Z80_FIX_REL8_BLK) {
                int64_t rel = (int64_t)actual_blk_off[fx->target] - (int64_t)(fx->pos + 1u);
                if (rel < -128 || rel > 127) {
                    rel8_overflow = true;
                    break;
                }
                patch_u8(ctx, fx->pos, (uint8_t)(int8_t)rel);
            } else if (fx->kind == Z80_FIX_REL8_LOC) {
                int64_t rel = (int64_t)ctx->loc_off[fx->target] - (int64_t)(fx->pos + 1u);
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

        if (need_anchor) {
            char aname[64];
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t anchor = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const Z80Fixup *fx = &ctx->fixups[fi];
                if (fx->kind == Z80_FIX_ABS16_BLK) {
                    int64_t add = (int64_t)(actual_blk_off[fx->target] - fn_start);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          anchor, R_Z80_16, add);
                } else if (fx->kind == Z80_FIX_ABS16_LOC) {
                    int64_t add = (int64_t)(ctx->loc_off[fx->target] - fn_start);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          anchor, R_Z80_16, add);
                }
            }
            /* Emit .rodata jump table entries referencing anchor + blk_off! */
            for (uint32_t jt = 0u; jt < ctx->jtab_count; ++jt) {
                const MJTable *t = &mf->jtables.data[jt];
                pir_obj_sec_align(ctx->obj, ro_sec, 2u);
                uint64_t jpos = ctx->obj->secs[ro_sec].len;
                char jname[64];
                snprintf(jname, sizeof(jname), ".Ljtab_%u_%u", mf->fn_index, jt);
                pir_obj_define_sym(ctx->obj, jname, true, ro_sec, jpos,
                                   (uint64_t)t->num_entries * 2u, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t e = 0u; e < t->num_entries; ++e) {
                    uint32_t tb = blk_redir ? blk_redir[t->targets[e]] : t->targets[e];
                    int64_t add = (int64_t)(actual_blk_off[tb] - fn_start);
                    uint64_t epos = ctx->obj->secs[ro_sec].len;
                    pir_obj_emit_u8(ctx->obj, ro_sec, 0u);
                    pir_obj_emit_u8(ctx->obj, ro_sec, 0u);
                    pir_obj_add_elf_reloc(ctx->obj, ro_sec, epos, anchor, R_Z80_16, add);
                }
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ctx->jtab_syms);
    ctx->jtab_syms   = NULL;
    ctx->jtab_count  = 0u;
    ctx->blk_redir   = NULL;
    ctx->blk_est_off = NULL;
    free(actual_blk_off);
    free(blk_est_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool z80_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                 const PirTargetSpec *target) {
    Z80EncCtx *ctx = (Z80EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool z80_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)mod; (void)target;
    Z80EncCtx *ctx = (Z80EncCtx *)em->ctx;
    free(ctx->fixups);
    free(ctx->loc_off);
    free(ctx->loc_def);
    ctx->fixups  = NULL;
    ctx->loc_off = NULL;
    ctx->loc_def = NULL;
    ctx->fix_len = 0u; ctx->fix_cap = 0u;
    ctx->loc_len = 0u; ctx->loc_cap = 0u;
    return true;
}

void pir_z80_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Z80EncCtx *ctx = (Z80EncCtx *)calloc(1u, sizeof(Z80EncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = z80_obj_emit_header;
    em->emit_function      = z80_obj_emit_function;
    em->emit_globals       = z80_obj_emit_globals;
    em->emit_module_footer = z80_obj_emit_footer;
}

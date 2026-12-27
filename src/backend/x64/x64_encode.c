/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "backend/x64/x86_common.h"
#include "obj/obj.h"

/* =========================================================================
 * x86-64 Direct MIR -> Machine-Code Encoder (ELF / Mach-O / PE-COFF)
 * ========================================================================= */

typedef enum {
    X64_FIX_REL32 = 0,   /* 32-bit PC-relative branch/LEA to block or local label */
    X64_FIX_JT_ENTRY,    /* Jump table 32-bit delta: blk_off - jt_off */
    X64_FIX_JT_RIP,      /* LEA r11, [rip + JT_jtid] (resolved in-section!) */
} X64FixKind;

typedef struct {
    PirObjBaseCtx        base;
    uint32_t             cur_sec;
    const uint32_t      *blk_redir;
    PirObjFixupVec       fixups;
    PirObjConstPool      fp_pool;
} X64EncCtx;

static uint32_t x64_redir(const X64EncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static uint64_t x64_pos(const X64EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

static void b1(X64EncCtx *ctx, uint8_t v)  { pir_obj_emit_u8(ctx->base.obj, ctx->cur_sec, v); }
static void b2(X64EncCtx *ctx, uint16_t v) { pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, v); }
static void b4(X64EncCtx *ctx, uint32_t v) { pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, v); }
static void b8(X64EncCtx *ctx, uint64_t v) { pir_obj_emit_u64_le(ctx->base.obj, ctx->cur_sec, v); }

static void x64_add_fixup(X64EncCtx *ctx, X64FixKind kind, uint64_t pos,
                          uint32_t target, uint64_t jt_base) {
    pir_obj_fixup_push(&ctx->fixups, (uint32_t)kind, ctx->cur_sec, pos, target, jt_base);
}

static uint32_t rnum(MPReg p) { return x64_reg_num(p) & 31u; }
static uint8_t x64_cc(MCond c) { return pir_x86_cc_code(c); }
static bool fits_i8(int64_t v) { return pir_x86_fits_i8(v); }

/* Emit REX prefix if needed (or forced for 8-bit spl/bpl/sil/dil). */
static void emit_rex(X64EncCtx *ctx, bool w, uint32_t r, uint32_t x, uint32_t b, bool force) {
    uint8_t rex = 0x40u
                | (w ? 0x08u : 0u)
                | ((r & 8u) ? 0x04u : 0u)
                | ((x & 8u) ? 0x02u : 0u)
                | ((b & 8u) ? 0x01u : 0u);
    if (force || rex != 0x40u) b1(ctx, rex);
}

static bool needs_byte_rex(uint32_t reg) { return reg >= 4u && reg <= 7u; }

static void emit_modrm_reg(X64EncCtx *ctx, uint32_t reg, uint32_t rm) {
    b1(ctx, pir_x86_modrm_reg(reg, rm));
}

/* Memory operand descriptor for ModRM/SIB emission */
typedef struct {
    bool        has_base;
    uint32_t    base;
    bool        has_idx;
    uint32_t    idx;
    uint8_t     scale; /* 0..3 => *1, *2, *4, *8 */
    int32_t     disp;
    bool        is_rip_sym;
    const char *sym_name;
    uint8_t     rip_imm_bytes; /* Trailing imm bytes after disp32 (0, 1, 2, or 4) */
} X64Mem;

static X64Mem mem_bd(MPReg base, int64_t disp) {
    X64Mem m = { true, rnum(base), false, 0u, 0u, (int32_t)disp, false, NULL, 0u };
    return m;
}

static X64Mem mem_op(const MOperand *base, int64_t disp) {
    if (base->kind == MOP_SYM) {
        X64Mem m = { false, 0u, false, 0u, 0u, (int32_t)(base->u.sym.offset + disp),
                     true, base->u.sym.name, 0u };
        return m;
    }
    return mem_bd(base->u.preg, disp);
}

static X64Mem mem_bidx(MPReg base, MPReg idx, uint8_t scale, int64_t disp) {
    X64Mem m = { true, rnum(base), true, rnum(idx), (uint8_t)(scale & 3u), (int32_t)disp,
                 false, NULL, 0u };
    return m;
}

static X64Mem mem_idx_only(MPReg idx, uint8_t scale, int64_t disp) {
    X64Mem m = { false, 0u, true, rnum(idx), (uint8_t)(scale & 3u), (int32_t)disp,
                 false, NULL, 0u };
    return m;
}

static void emit_rex_mem(X64EncCtx *ctx, bool w, uint32_t reg, const X64Mem *m, bool force) {
    uint32_t x = m->has_idx  ? m->idx  : 0u;
    uint32_t b = m->has_base ? m->base : 0u;
    emit_rex(ctx, w, reg, x, b, force);
}

static void emit_modrm_mem_scaled(X64EncCtx *ctx, uint32_t reg, const X64Mem *m,
                                  int32_t disp8_scale) {
    uint32_t r3 = reg & 7u;
    if (m->is_rip_sym) {
        uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, m->sym_name, false);
        PirObjRelocKind rk = (m->rip_imm_bytes == 1u) ? PIR_REL_X64_PC32_1
                           : (m->rip_imm_bytes == 2u) ? PIR_REL_X64_PC32_2
                           : (m->rip_imm_bytes == 4u) ? PIR_REL_X64_PC32_4
                                                      : PIR_REL_X64_PC32;
        b1(ctx, (uint8_t)((r3 << 3u) | 5u));
        uint64_t pos = x64_pos(ctx);
        b4(ctx, 0u);
        pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, pos, sym_idx, rk, (int64_t)m->disp);
        return;
    }
    if (!m->has_base && m->has_idx) {
        /* [idx*scale + disp32]: mod=00, rm=4, SIB(scale, idx, base=5) + disp32 */
        b1(ctx, (uint8_t)((r3 << 3u) | 4u));
        b1(ctx, (uint8_t)(((uint32_t)m->scale << 6u) | ((m->idx & 7u) << 3u) | 5u));
        b4(ctx, (uint32_t)m->disp);
        return;
    }
    uint32_t b3 = m->base & 7u;
    uint32_t mod;
    int32_t scaled_d8 = 0;
    if (m->disp == 0 && b3 != 5u) {
        mod = 0u;
    } else if (disp8_scale == 1 && fits_i8(m->disp)) {
        mod = 1u;
        scaled_d8 = m->disp;
    } else if (disp8_scale > 1 && (m->disp % disp8_scale) == 0 &&
               fits_i8(m->disp / disp8_scale)) {
        mod = 1u;
        scaled_d8 = m->disp / disp8_scale;
    } else {
        mod = 2u;
    }

    if (m->has_idx || b3 == 4u) {
        b1(ctx, (uint8_t)((mod << 6u) | (r3 << 3u) | 4u));
        uint32_t idx3 = m->has_idx ? (m->idx & 7u) : 4u;
        uint32_t sc   = m->has_idx ? (uint32_t)m->scale : 0u;
        b1(ctx, (uint8_t)((sc << 6u) | (idx3 << 3u) | b3));
    } else {
        b1(ctx, (uint8_t)((mod << 6u) | (r3 << 3u) | b3));
    }

    if (mod == 1u)      b1(ctx, (uint8_t)(int8_t)scaled_d8);
    else if (mod == 2u) b4(ctx, (uint32_t)m->disp);
}

static void emit_modrm_mem(X64EncCtx *ctx, uint32_t reg, const X64Mem *m) {
    emit_modrm_mem_scaled(ctx, reg, m, 1);
}

/* 3-byte VEX prefix: mmmmm in {1=0F, 2=0F38, 3=0F3A}, pp in {0=none, 1=66, 2=F3, 3=F2} */
static void emit_vex3(X64EncCtx *ctx, uint8_t mmmmm, uint8_t pp, bool L, bool W,
                      uint32_t reg, uint32_t vvvv, uint32_t idx, uint32_t rm) {
    uint8_t b1v = (uint8_t)((((reg & 8u) ? 0u : 1u) << 7u)
                          | (((idx & 8u) ? 0u : 1u) << 6u)
                          | (((rm  & 8u) ? 0u : 1u) << 5u)
                          | (mmmmm & 0x1Fu));
    uint8_t b2v = (uint8_t)((W ? 0x80u : 0u)
                          | (((~vvvv) & 0xFu) << 3u)
                          | (L ? 0x04u : 0u)
                          | (pp & 3u));
    b1(ctx, 0xC4u);
    b1(ctx, b1v);
    b1(ctx, b2v);
}

/* 4-byte EVEX prefix (full 0..31 regs, opmask aaa, zeroing z, embedded broadcast bcast):
 * mm in {1=0F, 2=0F38, 3=0F3A}, pp in {0=none, 1=66, 2=F3, 3=F2}, ll in {0=128, 1=256, 2=512}.
 * For reg-reg (mod==3), idx==0 and rm&16 encodes EVEX.X (P0 bit 6); for memory (mod!=3),
 * rm is a GP base (0..15) and idx&8 encodes EVEX.X (P0 bit 6). */
static void emit_evex_k(X64EncCtx *ctx, uint8_t mm, uint8_t pp, uint8_t ll, bool W,
                        uint32_t reg, uint32_t vvvv, uint32_t idx, uint32_t rm,
                        uint8_t aaa, bool z, bool bcast) {
    uint8_t p0 = (uint8_t)((((reg & 8u) ? 0u : 1u) << 7u)
                         | ((((idx & 8u) != 0u || (rm & 16u) != 0u) ? 0u : 1u) << 6u)
                         | (((rm  & 8u) ? 0u : 1u) << 5u)
                         | (((reg & 16u) ? 0u : 1u) << 4u)
                         | (mm & 3u));
    uint8_t p1 = (uint8_t)((W ? 0x80u : 0u)
                         | (((~vvvv) & 0xFu) << 3u)
                         | 0x04u
                         | (pp & 3u));
    uint8_t p2 = (uint8_t)((z ? 0x80u : 0u)
                         | ((ll & 3u) << 5u)
                         | (bcast ? 0x10u : 0u)
                         | ((((vvvv & 16u) != 0u || (idx & 16u) != 0u) ? 0u : 1u) << 3u)
                         | (aaa & 7u));
    b1(ctx, 0x62u);
    b1(ctx, p0);
    b1(ctx, p1);
    b1(ctx, p2);
}

static void emit_evex(X64EncCtx *ctx, uint8_t mm, uint8_t pp, uint8_t ll, bool W,
                      uint32_t reg, uint32_t vvvv, uint32_t idx, uint32_t rm) {
    emit_evex_k(ctx, mm, pp, ll, W, reg, vvvv, idx, rm, 0u, false, false);
}

static uint32_t intern_fp_const(X64EncCtx *ctx, uint64_t bits, uint8_t width, uint8_t elem_w) {
    return pir_obj_const_pool_intern(&ctx->fp_pool, ctx->base.obj, bits, width, elem_w);
}

/* ---- Reusable GP & SSE helpers ---- */

static void enc_mov_rr(X64EncCtx *ctx, uint8_t w, uint32_t dst, uint32_t src) {
    if (w == 2u) b1(ctx, 0x66u);
    bool f = (w == 1u) && (needs_byte_rex(dst) || needs_byte_rex(src));
    emit_rex(ctx, w == 8u, src, 0u, dst, f);
    b1(ctx, w == 1u ? 0x88u : 0x89u);
    emit_modrm_reg(ctx, src, dst);
}

static void enc_gp_load(X64EncCtx *ctx, uint32_t dst, const X64Mem *m,
                        uint8_t width, bool is_signed, bool sext64) {
    if (width == 1u) {
        emit_rex_mem(ctx, is_signed && sext64, dst, m, false);
        b1(ctx, 0x0Fu);
        b1(ctx, is_signed ? 0xBEu : 0xB6u);
        emit_modrm_mem(ctx, dst, m);
    } else if (width == 2u) {
        emit_rex_mem(ctx, is_signed && sext64, dst, m, false);
        b1(ctx, 0x0Fu);
        b1(ctx, is_signed ? 0xBFu : 0xB7u);
        emit_modrm_mem(ctx, dst, m);
    } else if (width == 4u) {
        if (is_signed && sext64) {
            emit_rex_mem(ctx, true, dst, m, false);
            b1(ctx, 0x63u); /* MOVSXD r64, r/m32 */
        } else {
            emit_rex_mem(ctx, false, dst, m, false);
            b1(ctx, 0x8Bu);
        }
        emit_modrm_mem(ctx, dst, m);
    } else {
        emit_rex_mem(ctx, true, dst, m, false);
        b1(ctx, 0x8Bu);
        emit_modrm_mem(ctx, dst, m);
    }
}

static void enc_gp_store(X64EncCtx *ctx, uint32_t src, const X64Mem *m, uint8_t width) {
    if (width == 2u) b1(ctx, 0x66u);
    emit_rex_mem(ctx, width == 8u, src, m, width == 1u && needs_byte_rex(src));
    b1(ctx, width == 1u ? 0x88u : 0x89u);
    emit_modrm_mem(ctx, src, m);
}

static void enc_store_imm(X64EncCtx *ctx, const X64Mem *m, uint8_t width, int64_t imm) {
    X64Mem mc = *m;
    mc.rip_imm_bytes = (width == 1u) ? 1u : (width == 2u) ? 2u : 4u;
    if (width == 2u) b1(ctx, 0x66u);
    emit_rex_mem(ctx, width == 8u, 0u, &mc, false);
    b1(ctx, width == 1u ? 0xC6u : 0xC7u);
    emit_modrm_mem(ctx, 0u, &mc);
    if (width == 1u)      b1(ctx, (uint8_t)imm);
    else if (width == 2u) b2(ctx, (uint16_t)imm);
    else                  b4(ctx, (uint32_t)imm);
}

static void enc_alu_rr(X64EncCtx *ctx, uint8_t op8, uint8_t op_r, uint8_t width,
                       uint32_t dst, uint32_t src) {
    if (width == 2u) b1(ctx, 0x66u);
    bool f = (width == 1u) && (needs_byte_rex(dst) || needs_byte_rex(src));
    emit_rex(ctx, width == 8u, src, 0u, dst, f);
    b1(ctx, width == 1u ? op8 : op_r);
    emit_modrm_reg(ctx, src, dst);
}

static void enc_alu_ri(X64EncCtx *ctx, uint32_t ext, uint8_t width, uint32_t dst, int64_t imm) {
    if (width == 2u) b1(ctx, 0x66u);
    emit_rex(ctx, width == 8u, 0u, 0u, dst, width == 1u && needs_byte_rex(dst));
    pir_x86_emit_alu_ri_core(ctx->base.obj, ctx->cur_sec, ext, width, dst, imm);
}

static void enc_shift_ri(X64EncCtx *ctx, uint32_t ext, uint8_t width, uint32_t dst, uint8_t cnt) {
    if (width == 2u) b1(ctx, 0x66u);
    emit_rex(ctx, width == 8u, 0u, 0u, dst, width == 1u && needs_byte_rex(dst));
    pir_x86_emit_shift_ri_core(ctx->base.obj, ctx->cur_sec, ext, width, dst, cnt);
}

static void enc_xmm_load_store(X64EncCtx *ctx, bool is_load, uint32_t reg,
                               const X64Mem *m, uint8_t width, uint32_t dom) {
    uint32_t idx = m->has_idx  ? m->idx  : 0u;
    uint32_t bas = m->has_base ? m->base : 0u;
    if (width >= 16u && (dom == 1u || dom == 2u)) {
        /* FP-domain vector load/store: dom=1 -> [v]movups (NP 0F 10/11, W0),
         * dom=2 -> [v]movupd (66 0F 10/11, W1 on EVEX). */
        uint8_t pp = (dom == 2u) ? 1u : 0u;
        bool evex_w = (dom == 2u);
        uint8_t op = is_load ? 0x10u : 0x11u;
        if (width == 64u || reg >= 16u) {
            uint8_t ll = (width == 64u) ? 2u : (width == 32u) ? 1u : 0u;
            emit_evex(ctx, 1u, pp, ll, evex_w, reg, 0u, idx, bas);
            b1(ctx, op);
            emit_modrm_mem_scaled(ctx, reg, m, (int32_t)width);
            return;
        }
        if (width == 32u || pir_x64_use_vex(ctx->base.target)) {
            emit_vex3(ctx, 1u, pp, width == 32u, false, reg, 0u, idx, bas);
            b1(ctx, op);
            emit_modrm_mem(ctx, reg, m);
            return;
        }
        if (dom == 2u) b1(ctx, 0x66u);
        emit_rex_mem(ctx, false, reg, m, false);
        b1(ctx, 0x0Fu); b1(ctx, op);
        emit_modrm_mem(ctx, reg, m);
        return;
    }
    if (width == 16u && dom == 3u) {
        /* Integer-domain 128-bit vector load/store: [v]movdqu / vmovdqu32 (F3 0F 6F/7F). */
        uint8_t op = is_load ? 0x6Fu : 0x7Fu;
        if (reg >= 16u) {
            emit_evex(ctx, 1u, 2u, 0u, false, reg, 0u, idx, bas);
            b1(ctx, op);
            emit_modrm_mem_scaled(ctx, reg, m, 16);
            return;
        }
        if (pir_x64_use_vex(ctx->base.target)) {
            emit_vex3(ctx, 1u, 2u, false, false, reg, 0u, idx, bas);
            b1(ctx, op);
            emit_modrm_mem(ctx, reg, m);
            return;
        }
        b1(ctx, 0xF3u);
        emit_rex_mem(ctx, false, reg, m, false);
        b1(ctx, 0x0Fu); b1(ctx, op);
        emit_modrm_mem(ctx, reg, m);
        return;
    }
    if (width == 64u || (width == 32u && reg >= 16u)) {
        /* VMOVDQU32 {ymm,zmm}, m (EVEX.{256,512}.F3.0F.W0 6F/7F) */
        emit_evex(ctx, 1u, 2u, width == 64u ? 2u : 1u, false, reg, 0u, idx, bas);
        b1(ctx, is_load ? 0x6Fu : 0x7Fu);
        emit_modrm_mem_scaled(ctx, reg, m, (int32_t)width);
        return;
    }
    if (width == 32u) {
        /* VMOVDQU ymm, m256 (F3 0F 6F) / m256, ymm (F3 0F 7F) */
        emit_vex3(ctx, 1u, 2u, true, false, reg, 0u, idx, bas);
        b1(ctx, is_load ? 0x6Fu : 0x7Fu);
        emit_modrm_mem(ctx, reg, m);
        return;
    }
    if (reg >= 16u) {
        uint8_t pp = (width == 4u) ? 2u : (width == 8u) ? 3u : 0u;
        emit_evex(ctx, 1u, pp, 0u, width == 8u, reg, 0u, idx, bas);
        b1(ctx, is_load ? 0x10u : 0x11u);
        emit_modrm_mem_scaled(ctx, reg, m, (int32_t)width);
        return;
    }
    if (pir_x64_use_vex(ctx->base.target)) {
        uint8_t pp = (width == 4u) ? 2u : (width == 8u) ? 3u : 0u; /* F3=vmovss, F2=vmovsd, none=vmovups */
        emit_vex3(ctx, 1u, pp, false, false, reg, 0u, idx, bas);
        b1(ctx, is_load ? 0x10u : 0x11u);
        emit_modrm_mem(ctx, reg, m);
        return;
    }
    if (width == 4u)      b1(ctx, 0xF3u); /* movss */
    else if (width == 8u) b1(ctx, 0xF2u); /* movsd */
    /* else 16u: movups (no mandatory prefix) */
    emit_rex_mem(ctx, false, reg, m, false);
    b1(ctx, 0x0Fu);
    b1(ctx, is_load ? 0x10u : 0x11u);
    emit_modrm_mem(ctx, reg, m);
}

/* Unified EVEX (64B or any reg>=16), VEX3 (32B or use_vex), or legacy SSE (16B) reg-reg encoder. */
static void enc_vec_rr(X64EncCtx *ctx, uint8_t w, bool use_vex,
                       uint8_t mm, uint8_t pp, bool evex_w, uint8_t op,
                       uint32_t d, uint32_t vvvv, uint32_t s) {
    if (w == 64u || d >= 16u || vvvv >= 16u || s >= 16u) {
        uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
        emit_evex(ctx, mm, pp, ll, evex_w, d, vvvv, 0u, s);
    } else if (w == 32u || use_vex) {
        emit_vex3(ctx, mm, pp, w == 32u, false, d, vvvv, 0u, s);
    } else {
        static const uint8_t PFX[4] = { 0u, 0x66u, 0xF3u, 0xF2u };
        if (PFX[pp] != 0u) b1(ctx, PFX[pp]);
        emit_rex(ctx, false, d, 0u, s, false);
        b1(ctx, 0x0Fu);
        if (mm == 2u)      b1(ctx, 0x38u);
        else if (mm == 3u) b1(ctx, 0x3Au);
    }
    b1(ctx, op);
    emit_modrm_reg(ctx, d, s);
}

static void enc_sse_op_rm(X64EncCtx *ctx, uint8_t pfx, uint8_t op2, uint32_t dst, const X64Mem *m) {
    if (pfx != 0u) b1(ctx, pfx);
    emit_rex_mem(ctx, false, dst, m, false);
    b1(ctx, 0x0Fu);
    b1(ctx, op2);
    emit_modrm_mem(ctx, dst, m);
}

static void enc_jmp_block(X64EncCtx *ctx, uint32_t dst_blk) {
    b1(ctx, 0xE9u);
    uint64_t pos = x64_pos(ctx);
    b4(ctx, 0u);
    x64_add_fixup(ctx, X64_FIX_REL32, pos, dst_blk, 0u);
}

static void enc_jcc_block(X64EncCtx *ctx, MCond c, uint32_t dst_blk) {
    b1(ctx, 0x0Fu);
    b1(ctx, (uint8_t)(0x80u | x64_cc(c)));
    uint64_t pos = x64_pos(ctx);
    b4(ctx, 0u);
    x64_add_fixup(ctx, X64_FIX_REL32, pos, dst_blk, 0u);
}

/* ---- Per-instruction x86-64 binary encoder ---- */

static bool x64_encode_inst(X64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    PirObj *obj = ctx->base.obj;
    const PirTargetSpec *target = ctx->base.target;
    const bool use_vex = pir_x64_use_vex(target);
    uint8_t w = ins->width;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_X64_MOV_RR:
            if (w == 8u && ins->ops[0].u.preg == ins->ops[1].u.preg) return true;
            enc_mov_rr(ctx, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg));
            return true;

        case MI_X64_MOV_RI: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint64_t uv  = (uint64_t)ins->ops[1].u.imm;
            if (uv == 0u && ins->aux_id == 1u) {
                enc_alu_rr(ctx, 0x30u, 0x31u, 4u, dst, dst); /* xor r32, r32 */
                return true;
            }
            if (w <= 4u || uv <= 0xFFFFFFFFULL) {
                emit_rex(ctx, false, 0u, 0u, dst, false);
                b1(ctx, (uint8_t)(0xB8u | (dst & 7u)));
                b4(ctx, (uint32_t)uv);
            } else if ((int64_t)uv >= INT32_MIN && (int64_t)uv <= INT32_MAX) {
                emit_rex(ctx, true, 0u, 0u, dst, false);
                b1(ctx, 0xC7u);
                emit_modrm_reg(ctx, 0u, dst);
                b4(ctx, (uint32_t)uv);
            } else {
                emit_rex(ctx, true, 0u, 0u, dst, false);
                b1(ctx, (uint8_t)(0xB8u | (dst & 7u)));
                b8(ctx, uv);
            }
            return true;
        }

        case MI_X64_MOVSX: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            if (ins->aux_width == 4u) {
                emit_rex(ctx, true, dst, 0u, src, false);
                b1(ctx, 0x63u);
                emit_modrm_reg(ctx, dst, src);
            } else {
                bool w64 = (w > 4u);
                emit_rex(ctx, w64, dst, 0u, src, ins->aux_width == 1u && needs_byte_rex(src));
                b1(ctx, 0x0Fu);
                b1(ctx, ins->aux_width == 1u ? 0xBEu : 0xBFu);
                emit_modrm_reg(ctx, dst, src);
            }
            return true;
        }

        case MI_X64_MOVZX: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            emit_rex(ctx, false, dst, 0u, src, ins->aux_width == 1u && needs_byte_rex(src));
            b1(ctx, 0x0Fu);
            b1(ctx, ins->aux_width == 1u ? 0xB6u : 0xB7u);
            emit_modrm_reg(ctx, dst, src);
            return true;
        }

        case MI_X64_MOV_RM: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            enc_gp_load(ctx, rnum(ins->ops[0].u.preg), &m, w, ins->is_signed, ins->aux_lane2 == 8u);
            return true;
        }

        case MI_X64_MOV_RM_IDX: {
            X64Mem m = mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            enc_gp_load(ctx, rnum(ins->ops[0].u.preg), &m, w, ins->is_signed, ins->aux_lane2 == 8u);
            return true;
        }

        case MI_X64_MOV_MR: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            enc_gp_store(ctx, rnum(ins->ops[0].u.preg), &m, w);
            return true;
        }

        case MI_X64_MOV_MR_IDX: {
            X64Mem m = mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            enc_gp_store(ctx, rnum(ins->ops[0].u.preg), &m, w);
            return true;
        }

        case MI_X64_MOVBE_RM:
        case MI_X64_MOVBE_RM_IDX: {
            X64Mem m = (ins->op == MI_X64_MOVBE_RM)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            uint32_t dst = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, dst, &m, false);
            b1(ctx, 0x0Fu); b1(ctx, 0x38u); b1(ctx, 0xF0u);
            emit_modrm_mem(ctx, dst, &m);
            if (w == 2u) {
                emit_rex(ctx, false, dst, 0u, dst, false);
                b1(ctx, 0x0Fu); b1(ctx, 0xB7u);
                emit_modrm_reg(ctx, dst, dst); /* movzx dst32, dst16 */
            }
            return true;
        }

        case MI_X64_MOVBE_MR:
        case MI_X64_MOVBE_MR_IDX: {
            X64Mem m = (ins->op == MI_X64_MOVBE_MR)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            uint32_t src = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, src, &m, false);
            b1(ctx, 0x0Fu); b1(ctx, 0x38u); b1(ctx, 0xF1u);
            emit_modrm_mem(ctx, src, &m);
            return true;
        }

        case MI_X64_MOV_MI: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            enc_store_imm(ctx, &m, w, ins->ops[0].u.imm);
            return true;
        }

        case MI_X64_MOV_MI_IDX: {
            X64Mem m = mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            enc_store_imm(ctx, &m, w, ins->ops[0].u.imm);
            return true;
        }

        case MI_X64_LEA: {
            X64Mem m = mem_bd(ins->ops[1].u.preg, ins->ops[2].u.imm);
            uint32_t dst = rnum(ins->ops[0].u.preg);
            emit_rex_mem(ctx, w > 4u, dst, &m, false);
            b1(ctx, 0x8Du);
            emit_modrm_mem(ctx, dst, &m);
            return true;
        }

        case MI_X64_LEA_IDX: {
            X64Mem m = (ins->op_count == 3u)
                ? mem_idx_only(ins->ops[1].u.preg, ins->aux_width, ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            uint32_t dst = rnum(ins->ops[0].u.preg);
            emit_rex_mem(ctx, w > 4u, dst, &m, false);
            b1(ctx, 0x8Du);
            emit_modrm_mem(ctx, dst, &m);
            return true;
        }

        case MI_X64_PUSH: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (r >= 8u) b1(ctx, 0x41u);
            b1(ctx, (uint8_t)(0x50u | (r & 7u)));
            return true;
        }

        case MI_X64_POP: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (r >= 8u) b1(ctx, 0x41u);
            b1(ctx, (uint8_t)(0x58u | (r & 7u)));
            return true;
        }

        case MI_X64_MOV_RSP: {
            if (ins->aux_id == 3u) {
                /* Static stack probe loop using r11 / r10 (64-bit REX.W) */
                uint64_t bytes = (uint64_t)ins->ops[0].u.imm;
                emit_rex(ctx, true, 0u, 0u, 11u, false);
                if (bytes <= (uint64_t)INT32_MAX) {
                    b1(ctx, 0xC7u); emit_modrm_reg(ctx, 0u, 11u); b4(ctx, (uint32_t)bytes);
                } else {
                    b1(ctx, (uint8_t)(0xB8u | (11u & 7u))); b8(ctx, bytes); /* movabs r11, imm64 */
                }
                uint64_t loop1 = x64_pos(ctx);
                enc_alu_ri(ctx, 7u, 8u, 11u, 4096); /* cmp r11, 4096 */
                b1(ctx, 0x76u); /* jbe rel8 -> label 2 */
                uint64_t jbe_pos = x64_pos(ctx);
                b1(ctx, 0u);
                enc_alu_ri(ctx, 5u, 8u, 4u, 4096);  /* sub rsp, 4096 */
                X64Mem sp0 = mem_bd(X64_RSP, 0);
                enc_gp_load(ctx, 10u, &sp0, 8u, false, false); /* mov r10, [rsp] */
                enc_alu_ri(ctx, 5u, 8u, 11u, 4096); /* sub r11, 4096 */
                int8_t back = (int8_t)((int64_t)loop1 - (int64_t)(x64_pos(ctx) + 2u));
                b1(ctx, 0xEBu); b1(ctx, (uint8_t)back);
                uint64_t lbl2 = x64_pos(ctx);
                obj->secs[ctx->cur_sec].data[jbe_pos] = (uint8_t)(int8_t)((int64_t)lbl2 - (int64_t)(jbe_pos + 1u));
                enc_alu_rr(ctx, 0x28u, 0x29u, 8u, 4u, 11u); /* sub rsp, r11 */
                enc_gp_load(ctx, 10u, &sp0, 8u, false, false); /* mov r10, [rsp] */
                return true;
            }
            uint32_t r0 = rnum(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) {
                enc_mov_rr(ctx, 8u, r0, 4u);
            } else if (ins->aux_id == 2u) {
                /* Dynamic alloca stack probe */
                X64Mem sp0 = mem_bd(X64_RSP, 0);
                enc_mov_rr(ctx, 8u, 11u, 4u);                  /* mov r11, rsp */
                enc_alu_rr(ctx, 0x38u, 0x39u, 8u, 11u, r0);    /* cmp r11, r0 */
                b1(ctx, 0x76u); uint64_t j3 = x64_pos(ctx); b1(ctx, 0u);
                uint64_t lbl1 = x64_pos(ctx);
                enc_alu_ri(ctx, 5u, 8u, 11u, 4096);            /* sub r11, 4096 */
                enc_alu_rr(ctx, 0x38u, 0x39u, 8u, 11u, r0);    /* cmp r11, r0 */
                b1(ctx, 0x76u); uint64_t j2 = x64_pos(ctx); b1(ctx, 0u);
                enc_mov_rr(ctx, 8u, 4u, 11u);                  /* mov rsp, r11 */
                emit_rex_mem(ctx, true, 1u, &sp0, false); b1(ctx, 0x83u); emit_modrm_mem(ctx, 1u, &sp0); b1(ctx, 0u); /* or qword [rsp], 0 */
                int8_t back = (int8_t)((int64_t)lbl1 - (int64_t)(x64_pos(ctx) + 2u));
                b1(ctx, 0xEBu); b1(ctx, (uint8_t)back);
                uint64_t lbl2 = x64_pos(ctx);
                obj->secs[ctx->cur_sec].data[j2] = (uint8_t)(int8_t)((int64_t)lbl2 - (int64_t)(j2 + 1u));
                enc_mov_rr(ctx, 8u, 4u, r0);                   /* mov rsp, r0 */
                emit_rex_mem(ctx, true, 1u, &sp0, false); b1(ctx, 0x83u); emit_modrm_mem(ctx, 1u, &sp0); b1(ctx, 0u);
                uint64_t lbl3 = x64_pos(ctx);
                obj->secs[ctx->cur_sec].data[j3] = (uint8_t)(int8_t)((int64_t)lbl3 - (int64_t)(j3 + 1u));
                enc_mov_rr(ctx, 8u, 4u, r0);                   /* mov rsp, r0 */
            } else {
                enc_mov_rr(ctx, 8u, 4u, r0);
            }
            return true;
        }

        case MI_X64_SYM_ADDR: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            const char *name = ins->ops[1].u.sym.name;
            if (name && strncmp(name, "__pir_lsda_", 11) == 0) {
                /* Table-driven unwind LSDA requires the assembly emitter path. */
                return false;
            }
            bool use_got     = ins->ops[1].u.sym.use_got;
            uint32_t sym_idx = pir_obj_find_or_add_sym(obj, name, false);
            PirObjFormat fmt = pir_asm_obj_format(target);
            emit_rex(ctx, true, dst, 0u, 0u, false);
            if (use_got && fmt != PIR_OBJ_COFF) {
                b1(ctx, 0x8Bu); /* mov dst, qword ptr [rip + sym@GOTPCREL] */
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
                uint64_t pos = x64_pos(ctx);
                b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_GOTPCREL, 0);
            } else {
                b1(ctx, 0x8Du); /* lea dst, [rip + sym (+ off)] */
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
                uint64_t pos = x64_pos(ctx);
                b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_PC32,
                                  ins->ops[1].u.sym.offset);
            }
            return true;
        }

        case MI_X64_TLS_ADDR: {
            const char *name = ins->ops[1].u.sym.name;
            uint32_t sym_idx = pir_obj_find_or_add_sym(obj, name, false);
            PirObjFormat fmt = pir_asm_obj_format(target);
            if (fmt == PIR_OBJ_MACHO) {
                /* mov rdi, [rip + sym@TLVP]; call [rdi] */
                emit_rex(ctx, true, 7u, 0u, 0u, false);
                b1(ctx, 0x8Bu);
                b1(ctx, (uint8_t)((7u << 3u) | 5u));
                uint64_t pos = x64_pos(ctx);
                b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_TLV, 0);
                b1(ctx, 0xFFu); b1(ctx, 0x17u); /* call qword ptr [rdi] */
            } else if (fmt == PIR_OBJ_COFF) {
                uint32_t dst = rnum(ins->ops[0].u.preg);
                uint32_t ti  = pir_obj_find_or_add_sym(obj, "_tls_index", false);
                /* mov r11d, dword ptr [rip + _tls_index] */
                emit_rex(ctx, false, 11u, 0u, 0u, false);
                b1(ctx, 0x8Bu); b1(ctx, (uint8_t)((3u << 3u) | 5u));
                uint64_t p0 = x64_pos(ctx); b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, p0, ti, PIR_REL_X64_PC32, 0);
                /* mov r10, qword ptr gs:[88]: 65 4C 8B 14 25 58 00 00 00 */
                b1(ctx, 0x65u); emit_rex(ctx, true, 10u, 0u, 0u, false);
                b1(ctx, 0x8Bu); b1(ctx, 0x14u); b1(ctx, 0x25u); b4(ctx, 88u);
                /* mov r10, qword ptr [r10 + r11*8] */
                X64Mem m1 = mem_bidx(X64_R10, X64_R11, 3u, 0);
                enc_gp_load(ctx, 10u, &m1, 8u, false, false);
                /* lea dst, [r10 + sym@SECREL32] (mod=10, disp32) */
                emit_rex(ctx, true, dst, 0u, 10u, false);
                b1(ctx, 0x8Du); b1(ctx, (uint8_t)(0x80u | ((dst & 7u) << 3u) | (10u & 7u)));
                uint64_t p1 = x64_pos(ctx); b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, p1, sym_idx, PIR_REL_X64_SECREL, 0);
            } else {
                /* ELF: mov dst, qword ptr fs:[0] -> 64 REX.W 8B modrm(0,dst,4) SIB(25) disp32(0) */
                uint32_t dst = rnum(ins->ops[0].u.preg);
                b1(ctx, 0x64u);
                emit_rex(ctx, true, dst, 0u, 0u, false);
                b1(ctx, 0x8Bu);
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 4u));
                b1(ctx, 0x25u);
                b4(ctx, 0u);
                if (ins->ops[1].u.sym.use_got) {
                    /* add dst, qword ptr [rip + sym@GOTTPOFF] */
                    emit_rex(ctx, true, dst, 0u, 0u, false);
                    b1(ctx, 0x03u);
                    b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
                    uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
                    pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_GOTTPOFF, 0);
                } else {
                    /* lea dst, [dst + sym@TPOFF] (mod=10, disp32) */
                    emit_rex(ctx, true, dst, 0u, dst, false);
                    b1(ctx, 0x8Du);
                    if ((dst & 7u) == 4u) {
                        b1(ctx, (uint8_t)(0x80u | ((dst & 7u) << 3u) | 4u));
                        b1(ctx, 0x24u);
                    } else {
                        b1(ctx, (uint8_t)(0x80u | ((dst & 7u) << 3u) | (dst & 7u)));
                    }
                    uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
                    pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_TPOFF32, 0);
                }
            }
            return true;
        }

        /* ---- Integer ALU reg-reg ---- */

        case MI_X64_ADD_RR:  enc_alu_rr(ctx, 0x00u, 0x01u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_OR_RR:   enc_alu_rr(ctx, 0x08u, 0x09u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_ADC_RR:  enc_alu_rr(ctx, 0x10u, 0x11u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SBB_RR:  enc_alu_rr(ctx, 0x18u, 0x19u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_AND_RR:  enc_alu_rr(ctx, 0x20u, 0x21u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SUB_RR:  enc_alu_rr(ctx, 0x28u, 0x29u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_XOR_RR:  enc_alu_rr(ctx, 0x30u, 0x31u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CMP_RR:  enc_alu_rr(ctx, 0x38u, 0x39u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_TEST_RR: enc_alu_rr(ctx, 0x84u, 0x85u, w, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;

        case MI_X64_BT_RR: {
            uint32_t base = rnum(ins->ops[0].u.preg);
            uint32_t idx  = rnum(ins->ops[1].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, idx, 0u, base, false);
            b1(ctx, 0x0Fu); b1(ctx, 0xA3u);
            emit_modrm_reg(ctx, idx, base);
            return true;
        }

        case MI_X64_IMUL_RR: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, dst, 0u, src, false);
            b1(ctx, 0x0Fu); b1(ctx, 0xAFu);
            emit_modrm_reg(ctx, dst, src);
            return true;
        }

        /* ---- Integer ALU reg-imm & shifts ---- */

        case MI_X64_ADD_RI: enc_alu_ri(ctx, 0u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_OR_RI:  enc_alu_ri(ctx, 1u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_ADC_RI: enc_alu_ri(ctx, 2u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_SBB_RI: enc_alu_ri(ctx, 3u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_AND_RI: enc_alu_ri(ctx, 4u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_SUB_RI: enc_alu_ri(ctx, 5u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_XOR_RI: enc_alu_ri(ctx, 6u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;
        case MI_X64_CMP_RI: enc_alu_ri(ctx, 7u, w, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm); return true;

        case MI_X64_TEST_RI: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            int64_t imm  = ins->ops[1].u.imm;
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, 0u, 0u, dst, w == 1u && needs_byte_rex(dst));
            b1(ctx, w == 1u ? 0xF6u : 0xF7u);
            emit_modrm_reg(ctx, 0u, dst);
            if (w == 1u)      b1(ctx, (uint8_t)imm);
            else if (w == 2u) b2(ctx, (uint16_t)imm);
            else              b4(ctx, (uint32_t)imm);
            return true;
        }

        case MI_X64_ROL_RI: enc_shift_ri(ctx, 0u, w, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_ROR_RI: enc_shift_ri(ctx, 1u, w, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SHL_RI: enc_shift_ri(ctx, 4u, w, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SHR_RI: enc_shift_ri(ctx, 5u, w, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SAR_RI: enc_shift_ri(ctx, 7u, w, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;

        case MI_X64_SHRD_RI:
        case MI_X64_SHLD_RI: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, src, 0u, dst, false);
            b1(ctx, 0x0Fu);
            b1(ctx, ins->op == MI_X64_SHRD_RI ? 0xACu : 0xA4u);
            emit_modrm_reg(ctx, src, dst);
            b1(ctx, (uint8_t)ins->ops[2].u.imm);
            return true;
        }

        case MI_X64_ALU_RM:
        case MI_X64_ALU_RM_IDX: {
            X64Mem m = (ins->op == MI_X64_ALU_RM)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            uint32_t dst = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, dst, &m, w == 1u && needs_byte_rex(dst));
            if (ins->aux_id == (uint32_t)MI_X64_IMUL_RR) {
                b1(ctx, 0x0Fu); b1(ctx, 0xAFu);
            } else {
                uint8_t op = (ins->aux_id == (uint32_t)MI_X64_ADD_RR) ? 0x03u
                           : (ins->aux_id == (uint32_t)MI_X64_SUB_RR) ? 0x2Bu
                           : (ins->aux_id == (uint32_t)MI_X64_AND_RR) ? 0x23u
                           : (ins->aux_id == (uint32_t)MI_X64_OR_RR)  ? 0x0Bu : 0x33u;
                b1(ctx, (w == 1u) ? (uint8_t)(op - 1u) : op);
            }
            emit_modrm_mem(ctx, dst, &m);
            return true;
        }

        case MI_X64_ALU_MI: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            int64_t imm = ins->ops[0].u.imm;
            uint32_t sub = (ins->aux_id == (uint32_t)MI_X64_ADD_RI) ? 0u
                         : (ins->aux_id == (uint32_t)MI_X64_OR_RI)  ? 1u
                         : (ins->aux_id == (uint32_t)MI_X64_AND_RI) ? 4u
                         : (ins->aux_id == (uint32_t)MI_X64_SUB_RI) ? 5u : 6u;
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, 0u, &m, false);
            if (w == 1u) {
                m.rip_imm_bytes = 1u;
                b1(ctx, 0x80u); emit_modrm_mem(ctx, sub, &m); b1(ctx, (uint8_t)imm);
            } else if (fits_i8(imm)) {
                m.rip_imm_bytes = 1u;
                b1(ctx, 0x83u); emit_modrm_mem(ctx, sub, &m); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                m.rip_imm_bytes = (w == 2u) ? 2u : 4u;
                b1(ctx, 0x81u); emit_modrm_mem(ctx, sub, &m);
                if (w == 2u) b2(ctx, (uint16_t)imm);
                else         b4(ctx, (uint32_t)imm);
            }
            return true;
        }

        case MI_X64_CMP_RM:
        case MI_X64_CMP_RM_IDX: {
            X64Mem m = (ins->op == MI_X64_CMP_RM)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            uint32_t reg = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, reg, &m, w == 1u && needs_byte_rex(reg));
            if (ins->aux_id != 0u) b1(ctx, w == 1u ? 0x38u : 0x39u); /* cmp mem, reg */
            else                   b1(ctx, w == 1u ? 0x3Au : 0x3Bu); /* cmp reg, mem */
            emit_modrm_mem(ctx, reg, &m);
            return true;
        }

        case MI_X64_CMP_MI:
        case MI_X64_CMP_MI_IDX: {
            X64Mem m = (ins->op == MI_X64_CMP_MI)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            int64_t imm = ins->ops[0].u.imm;
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, 0u, &m, false);
            if (w == 1u) {
                m.rip_imm_bytes = 1u;
                b1(ctx, 0x80u); emit_modrm_mem(ctx, 7u, &m); b1(ctx, (uint8_t)imm);
            } else if (fits_i8(imm)) {
                m.rip_imm_bytes = 1u;
                b1(ctx, 0x83u); emit_modrm_mem(ctx, 7u, &m); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                m.rip_imm_bytes = (w == 2u) ? 2u : 4u;
                b1(ctx, 0x81u); emit_modrm_mem(ctx, 7u, &m);
                if (w == 2u) b2(ctx, (uint16_t)imm);
                else         b4(ctx, (uint32_t)imm);
            }
            return true;
        }

        case MI_X64_TEST_MI:
        case MI_X64_TEST_MI_IDX: {
            X64Mem m = (ins->op == MI_X64_TEST_MI)
                ? mem_op(&ins->ops[1], ins->ops[2].u.imm)
                : mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            int64_t imm = ins->ops[0].u.imm;
            m.rip_imm_bytes = (w == 1u) ? 1u : (w == 2u) ? 2u : 4u;
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, 0u, &m, false);
            b1(ctx, w == 1u ? 0xF6u : 0xF7u);
            emit_modrm_mem(ctx, 0u, &m);
            if (w == 1u)      b1(ctx, (uint8_t)imm);
            else if (w == 2u) b2(ctx, (uint16_t)imm);
            else              b4(ctx, (uint32_t)imm);
            return true;
        }

        case MI_X64_IMUL_RRI: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            int64_t imm  = ins->ops[2].u.imm;
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, dst, 0u, src, false);
            if (fits_i8(imm)) {
                b1(ctx, 0x6Bu); emit_modrm_reg(ctx, dst, src); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                b1(ctx, 0x69u); emit_modrm_reg(ctx, dst, src);
                if (w == 2u) b2(ctx, (uint16_t)imm);
                else         b4(ctx, (uint32_t)imm);
            }
            return true;
        }

        case MI_X64_MUL_1: case MI_X64_IMUL_1:
        case MI_X64_DIV:   case MI_X64_IDIV:
        case MI_X64_NOT:   case MI_X64_NEG: {
            uint32_t ext = (ins->op == MI_X64_NOT)    ? 2u
                         : (ins->op == MI_X64_NEG)    ? 3u
                         : (ins->op == MI_X64_MUL_1)  ? 4u
                         : (ins->op == MI_X64_IMUL_1) ? 5u
                         : (ins->op == MI_X64_DIV)    ? 6u : 7u;
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, 0u, 0u, r, w == 1u && needs_byte_rex(r));
            b1(ctx, w == 1u ? 0xF6u : 0xF7u);
            emit_modrm_reg(ctx, ext, r);
            return true;
        }

        case MI_X64_CQO:
            if (w > 4u) b1(ctx, 0x48u);
            b1(ctx, 0x99u);
            return true;

        case MI_X64_ROL_CL: case MI_X64_ROR_CL:
        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL: {
            uint32_t ext = (ins->op == MI_X64_ROL_CL) ? 0u
                         : (ins->op == MI_X64_ROR_CL) ? 1u
                         : (ins->op == MI_X64_SHL_CL) ? 4u
                         : (ins->op == MI_X64_SHR_CL) ? 5u : 7u;
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, 0u, 0u, r, w == 1u && needs_byte_rex(r));
            b1(ctx, w == 1u ? 0xD2u : 0xD3u);
            emit_modrm_reg(ctx, ext, r);
            return true;
        }

        case MI_X64_BSR: case MI_X64_BSF: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            if (ins->op == MI_X64_BSF) b1(ctx, 0xF3u); /* rep bsf -> tzcnt on BMI1+ */
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex(ctx, w == 8u, dst, 0u, src, false);
            b1(ctx, 0x0Fu);
            b1(ctx, ins->op == MI_X64_BSR ? 0xBDu : 0xBCu);
            emit_modrm_reg(ctx, dst, src);
            return true;
        }

        case MI_X64_POPCNT:
        case MI_X64_LZCNT:
        case MI_X64_TZCNT: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            uint8_t op2 = (ins->op == MI_X64_POPCNT) ? 0xB8u
                        : (ins->op == MI_X64_LZCNT)  ? 0xBDu : 0xBCu;
            b1(ctx, 0xF3u);
            emit_rex(ctx, w == 8u, dst, 0u, src, false);
            b1(ctx, 0x0Fu);
            b1(ctx, op2);
            emit_modrm_reg(ctx, dst, src);
            return true;
        }

        case MI_X64_BSWAP: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (w == 2u) {
                enc_shift_ri(ctx, 0u, 2u, r, 8u); /* rol r16, 8 */
                emit_rex(ctx, false, r, 0u, r, false);
                b1(ctx, 0x0Fu); b1(ctx, 0xB7u); emit_modrm_reg(ctx, r, r); /* movzx r32, r16 */
            } else {
                emit_rex(ctx, w == 8u, 0u, 0u, r, false);
                b1(ctx, 0x0Fu);
                b1(ctx, (uint8_t)(0xC8u | (r & 7u)));
            }
            return true;
        }

        case MI_X64_ANDN: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg); /* inverted operand (~s1 & s2) */
            uint32_t s2 = rnum(ins->ops[2].u.preg);
            emit_vex3(ctx, 2u, 0u, false, w == 8u, d, s1, 0u, s2);
            b1(ctx, 0xF2u);
            emit_modrm_reg(ctx, d, s2);
            return true;
        }

        case MI_X64_BLSR:
        case MI_X64_BLSI: {
            uint32_t d   = rnum(ins->ops[0].u.preg);
            uint32_t s   = rnum(ins->ops[1].u.preg);
            uint32_t ext = (ins->op == MI_X64_BLSR) ? 1u : 3u;
            emit_vex3(ctx, 2u, 0u, false, w == 8u, 0u, d, 0u, s);
            b1(ctx, 0xF3u);
            emit_modrm_reg(ctx, ext, s);
            return true;
        }

        case MI_X64_SHLX:
        case MI_X64_SHRX:
        case MI_X64_SARX:
        case MI_X64_BZHI: {
            uint32_t d   = rnum(ins->ops[0].u.preg);
            uint32_t s   = rnum(ins->ops[1].u.preg);
            uint32_t cnt = rnum(ins->ops[2].u.preg);
            uint8_t pp = (ins->op == MI_X64_SHLX) ? 1u
                       : (ins->op == MI_X64_SHRX) ? 3u
                       : (ins->op == MI_X64_SARX) ? 2u : 0u;
            uint8_t op = (ins->op == MI_X64_BZHI) ? 0xF5u : 0xF7u;
            emit_vex3(ctx, 2u, pp, false, w == 8u, d, cnt, 0u, s);
            b1(ctx, op); emit_modrm_reg(ctx, d, s);
            return true;
        }

        case MI_X64_RORX: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            emit_vex3(ctx, 3u, 3u, false, w == 8u, d, 0u, 0u, s);
            b1(ctx, 0xF0u); emit_modrm_reg(ctx, d, s);
            b1(ctx, (uint8_t)ins->ops[2].u.imm);
            return true;
        }

        case MI_X64_MULX: {
            uint32_t d_hi = rnum(ins->ops[0].u.preg);
            uint32_t d_lo = rnum(ins->ops[1].u.preg);
            uint32_t s    = rnum(ins->ops[2].u.preg);
            emit_vex3(ctx, 2u, 3u, false, w == 8u, d_hi, d_lo, 0u, s);
            b1(ctx, 0xF6u); emit_modrm_reg(ctx, d_hi, s);
            return true;
        }

        case MI_X64_SETCC: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            emit_rex(ctx, false, 0u, 0u, d, needs_byte_rex(d));
            b1(ctx, 0x0Fu);
            b1(ctx, (uint8_t)(0x90u | x64_cc(ins->ops[1].u.cond)));
            emit_modrm_reg(ctx, 0u, d);
            /* movzx d32, d8 */
            emit_rex(ctx, false, d, 0u, d, needs_byte_rex(d));
            b1(ctx, 0x0Fu); b1(ctx, 0xB6u); emit_modrm_reg(ctx, d, d);
            return true;
        }

        case MI_X64_CMOVCC: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t src = rnum(ins->ops[1].u.preg);
            emit_rex(ctx, w > 4u, dst, 0u, src, false);
            b1(ctx, 0x0Fu);
            b1(ctx, (uint8_t)(0x40u | x64_cc(ins->ops[2].u.cond)));
            emit_modrm_reg(ctx, dst, src);
            return true;
        }

        case MI_X64_MFENCE:
            b1(ctx, 0x0Fu); b1(ctx, 0xAEu); b1(ctx, 0xF0u);
            return true;

        case MI_X64_ATOMIC_RMW: {
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (rop == PIR_RMW_XCHG) {
                X64Mem m = mem_bd(ins->ops[1].u.preg, 0);
                uint32_t r = rnum(ins->ops[0].u.preg);
                if (w == 2u) b1(ctx, 0x66u);
                emit_rex_mem(ctx, w == 8u, r, &m, w == 1u && needs_byte_rex(r));
                b1(ctx, w == 1u ? 0x86u : 0x87u);
                emit_modrm_mem(ctx, r, &m);
            } else if (rop == PIR_RMW_ADD || rop == PIR_RMW_SUB) {
                X64Mem m = mem_bd(ins->ops[1].u.preg, 0);
                uint32_t r = rnum(ins->ops[0].u.preg);
                b1(ctx, 0xF0u); /* LOCK */
                if (w == 2u) b1(ctx, 0x66u);
                emit_rex_mem(ctx, w == 8u, r, &m, w == 1u && needs_byte_rex(r));
                b1(ctx, 0x0Fu); b1(ctx, w == 1u ? 0xC0u : 0xC1u);
                emit_modrm_mem(ctx, r, &m);
            } else if (rop == PIR_RMW_AND || rop == PIR_RMW_OR || rop == PIR_RMW_XOR) {
                X64Mem m = mem_bd(ins->ops[0].u.preg, 0);
                uint32_t val = rnum(ins->ops[1].u.preg);
                uint32_t rt  = rnum(ins->ops[3].u.preg);
                /* mov rax_w, [ptr] */
                if (w == 2u) b1(ctx, 0x66u);
                emit_rex_mem(ctx, w == 8u, 0u, &m, false);
                b1(ctx, w == 1u ? 0x8Au : 0x8Bu);
                emit_modrm_mem(ctx, 0u, &m);
                uint64_t loop = x64_pos(ctx);
                enc_mov_rr(ctx, w, rt, 0u);
                if (rop == PIR_RMW_AND)      enc_alu_rr(ctx, 0x20u, 0x21u, w, rt, val);
                else if (rop == PIR_RMW_OR)  enc_alu_rr(ctx, 0x08u, 0x09u, w, rt, val);
                else                         enc_alu_rr(ctx, 0x30u, 0x31u, w, rt, val);
                b1(ctx, 0xF0u);
                if (w == 2u) b1(ctx, 0x66u);
                emit_rex_mem(ctx, w == 8u, rt, &m, w == 1u && needs_byte_rex(rt));
                b1(ctx, 0x0Fu); b1(ctx, w == 1u ? 0xB0u : 0xB1u);
                emit_modrm_mem(ctx, rt, &m);
                int8_t back = (int8_t)((int64_t)loop - (int64_t)(x64_pos(ctx) + 2u));
                b1(ctx, 0x75u); b1(ctx, (uint8_t)back); /* jne loop */
            } else {
                return false;
            }
            return true;
        }

        case MI_X64_ATOMIC_CAS: {
            X64Mem m = mem_bd(ins->ops[1].u.preg, 0);
            uint32_t des = rnum(ins->ops[2].u.preg);
            uint32_t ok  = rnum(ins->ops[0].u.preg);
            b1(ctx, 0xF0u);
            if (w == 2u) b1(ctx, 0x66u);
            emit_rex_mem(ctx, w == 8u, des, &m, w == 1u && needs_byte_rex(des));
            b1(ctx, 0x0Fu); b1(ctx, w == 1u ? 0xB0u : 0xB1u);
            emit_modrm_mem(ctx, des, &m);
            /* sete ok8; movzx ok32, ok8 */
            emit_rex(ctx, false, 0u, 0u, ok, needs_byte_rex(ok));
            b1(ctx, 0x0Fu); b1(ctx, 0x94u); emit_modrm_reg(ctx, 0u, ok);
            emit_rex(ctx, false, ok, 0u, ok, needs_byte_rex(ok));
            b1(ctx, 0x0Fu); b1(ctx, 0xB6u); emit_modrm_reg(ctx, ok, ok);
            return true;
        }

        /* ---- SSE2 / AVX2 ---- */

        case MI_X64_MOVX_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (w >= 32u) enc_vec_rr(ctx, w, true, 1u, 2u, false, 0x6Fu, d, 0u, s);
            else          enc_vec_rr(ctx, w, use_vex, 1u, 0u, false, 0x28u, d, 0u, s);
            return true;
        }

        case MI_X64_MOVX_RM: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            enc_xmm_load_store(ctx, true, rnum(ins->ops[0].u.preg), &m, w, ins->aux_id);
            return true;
        }

        case MI_X64_MOVX_RM_IDX: {
            X64Mem m = mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            enc_xmm_load_store(ctx, true, rnum(ins->ops[0].u.preg), &m, w, ins->aux_id);
            return true;
        }

        case MI_X64_MOVX_MR: {
            X64Mem m = mem_op(&ins->ops[1], ins->ops[2].u.imm);
            enc_xmm_load_store(ctx, false, rnum(ins->ops[0].u.preg), &m, w, ins->aux_id);
            return true;
        }

        case MI_X64_MOVX_MR_IDX: {
            X64Mem m = mem_bidx(ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            enc_xmm_load_store(ctx, false, rnum(ins->ops[0].u.preg), &m, w, ins->aux_id);
            return true;
        }

        case MI_X64_MOVX_RI: {
            uint32_t dst  = rnum(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (w >= 16u) {
                uint8_t vw = (w == 64u) ? 64u : (w == 32u) ? 32u : 16u;
                uint8_t ew = (ins->aux_width == 4u) ? 4u : 8u;
                if ((ew == 4u ? (bits & 0xFFFFFFFFULL) : bits) == 0u) {
                    if (vw == 64u) {
                        enc_vec_rr(ctx, 64u, use_vex, 1u, 1u, false, 0xEFu, dst, dst, dst);
                    } else {
                        enc_vec_rr(ctx, vw, use_vex, 1u, 0u, false, 0x57u, dst, dst, dst);
                    }
                    return true;
                }
                uint32_t sym = intern_fp_const(ctx, bits, vw, ew);
                if (vw == 64u || (vw == 32u && dst >= 16u)) {
                    emit_evex(ctx, 1u, 2u, vw == 64u ? 2u : 1u, false, dst, 0u, 0u, 0u);
                    b1(ctx, 0x6Fu);
                } else if (vw == 32u) {
                    emit_vex3(ctx, 1u, 2u, true, false, dst, 0u, 0u, 0u);
                    b1(ctx, 0x6Fu);
                } else if (dst >= 16u) {
                    emit_evex(ctx, 1u, 0u, 0u, false, dst, 0u, 0u, 0u);
                    b1(ctx, 0x10u);
                } else if (use_vex) {
                    emit_vex3(ctx, 1u, 0u, false, false, dst, 0u, 0u, 0u);
                    b1(ctx, 0x10u);
                } else {
                    emit_rex(ctx, false, dst, 0u, 0u, false);
                    b1(ctx, 0x0Fu); b1(ctx, 0x10u);
                }
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
                uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym, PIR_REL_X64_PC32, 0);
                return true;
            }
            uint8_t fw = (w <= 4u) ? 4u : 8u;
            if ((fw == 4u ? (bits & 0xFFFFFFFFULL) : bits) == 0u) {
                enc_vec_rr(ctx, 16u, use_vex, 1u, 0u, false, 0x57u, dst, dst, dst);
                return true;
            }
            uint32_t sym = intern_fp_const(ctx, bits, fw, fw);
            if (dst >= 16u) {
                emit_evex(ctx, 1u, fw == 4u ? 2u : 3u, 0u, fw == 8u, dst, 0u, 0u, 0u);
                b1(ctx, 0x10u);
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
            } else if (use_vex) {
                emit_vex3(ctx, 1u, fw == 4u ? 2u : 3u, false, false, dst, 0u, 0u, 0u);
                b1(ctx, 0x10u);
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
            } else {
                b1(ctx, fw == 4u ? 0xF3u : 0xF2u);
                emit_rex(ctx, false, dst, 0u, 0u, false);
                b1(ctx, 0x0Fu); b1(ctx, 0x10u);
                b1(ctx, (uint8_t)(((dst & 7u) << 3u) | 5u));
            }
            uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
            pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym, PIR_REL_X64_PC32, 0);
            return true;
        }

        case MI_X64_FP_RM:
        case MI_X64_FP_RM_IDX: {
            bool is_3op = (ins->op == MI_X64_FP_RM) ? (ins->op_count == 4u)
                                                    : (ins->op_count == 5u);
            uint32_t mbase = is_3op ? 2u : 1u;
            X64Mem m = (ins->op == MI_X64_FP_RM)
                ? mem_op(&ins->ops[mbase], ins->ops[mbase + 1u].u.imm)
                : mem_bidx(ins->ops[mbase].u.preg, ins->ops[mbase + 1u].u.preg,
                           ins->aux_width, ins->ops[mbase + 2u].u.imm);
            uint32_t dst  = rnum(ins->ops[0].u.preg);
            uint8_t pp = 0u, op2 = 0u;
            bool is_ucomi = false;
            bool evex_w   = false;
            bool is_bcast = (ins->aux_lane2 == 1u);
            switch ((unsigned)ins->aux_id) {
                case MI_X64_ADDSS:   pp = 2u; op2 = 0x58u; break;
                case MI_X64_ADDSD:   pp = 3u; op2 = 0x58u; evex_w = true; break;
                case MI_X64_SUBSS:   pp = 2u; op2 = 0x5Cu; break;
                case MI_X64_SUBSD:   pp = 3u; op2 = 0x5Cu; evex_w = true; break;
                case MI_X64_MULSS:   pp = 2u; op2 = 0x59u; break;
                case MI_X64_MULSD:   pp = 3u; op2 = 0x59u; evex_w = true; break;
                case MI_X64_DIVSS:   pp = 2u; op2 = 0x5Eu; break;
                case MI_X64_DIVSD:   pp = 3u; op2 = 0x5Eu; evex_w = true; break;
                case MI_X64_ADDPS:   pp = 0u; op2 = 0x58u; break;
                case MI_X64_ADDPD:   pp = 1u; op2 = 0x58u; evex_w = true; break;
                case MI_X64_SUBPS:   pp = 0u; op2 = 0x5Cu; break;
                case MI_X64_SUBPD:   pp = 1u; op2 = 0x5Cu; evex_w = true; break;
                case MI_X64_MULPS:   pp = 0u; op2 = 0x59u; break;
                case MI_X64_MULPD:   pp = 1u; op2 = 0x59u; evex_w = true; break;
                case MI_X64_DIVPS:   pp = 0u; op2 = 0x5Eu; break;
                case MI_X64_DIVPD:   pp = 1u; op2 = 0x5Eu; evex_w = true; break;
                case MI_X64_PADDB:   pp = 1u; op2 = 0xFCu; break;
                case MI_X64_PADDW:   pp = 1u; op2 = 0xFDu; break;
                case MI_X64_PADDD:   pp = 1u; op2 = 0xFEu; break;
                case MI_X64_PADDQ:   pp = 1u; op2 = 0xD4u; evex_w = true; break;
                case MI_X64_PSUBB:   pp = 1u; op2 = 0xF8u; break;
                case MI_X64_PSUBW:   pp = 1u; op2 = 0xF9u; break;
                case MI_X64_PSUBD:   pp = 1u; op2 = 0xFAu; break;
                case MI_X64_PSUBQ:   pp = 1u; op2 = 0xFBu; evex_w = true; break;
                case MI_X64_PAND:    pp = 1u; op2 = 0xDBu; break;
                case MI_X64_POR:     pp = 1u; op2 = 0xEBu; break;
                case MI_X64_PXOR:    pp = 1u; op2 = 0xEFu; break;
                case MI_X64_UCOMISS: pp = 0u; op2 = 0x2Eu; is_ucomi = true; break;
                case MI_X64_UCOMISD: pp = 1u; op2 = 0x2Eu; is_ucomi = true; evex_w = true; break;
                default: return false;
            }
            uint32_t vvvv = is_ucomi ? 0u : (is_3op ? rnum(ins->ops[1].u.preg) : dst);
            if (w == 64u || dst >= 16u || vvvv >= 16u || is_bcast) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                int32_t dscale = is_bcast ? (evex_w ? 8 : 4) : (int32_t)w;
                emit_evex_k(ctx, 1u, pp, ll, evex_w, dst, vvvv,
                            m.has_idx ? m.idx : 0u, m.has_base ? m.base : 0u,
                            0u, false, is_bcast);
                b1(ctx, op2);
                emit_modrm_mem_scaled(ctx, dst, &m, dscale);
            } else if (w == 32u || use_vex || is_3op) {
                emit_vex3(ctx, 1u, pp, w == 32u, false, dst, vvvv,
                          m.has_idx ? m.idx : 0u, m.has_base ? m.base : 0u);
                b1(ctx, op2);
                emit_modrm_mem(ctx, dst, &m);
            } else {
                static const uint8_t PFX[4] = { 0u, 0x66u, 0xF3u, 0xF2u };
                enc_sse_op_rm(ctx, PFX[pp], op2, dst, &m);
            }
            return true;
        }

        case MI_X64_ANDPS:
        case MI_X64_XORPS: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            bool is_imm2 = (ins->op_count == 2u && ins->ops[1].kind == MOP_IMM);
            bool is_imm3 = (ins->op_count == 3u && ins->ops[2].kind == MOP_IMM);
            if (is_imm2 || is_imm3) {
                uint8_t pool_w = (w == 64u) ? 64u : (w == 32u) ? 32u : 16u;
                uint8_t ew = (ins->aux_width == 4u) ? 4u : 8u;
                uint64_t imm_v = (uint64_t)ins->ops[is_imm3 ? 2u : 1u].u.imm;
                uint32_t v = is_imm3 ? rnum(ins->ops[1].u.preg) : d;
                uint32_t sym = intern_fp_const(ctx, imm_v, pool_w, ew);
                uint8_t op2 = (pool_w == 64u) ? (ins->op == MI_X64_ANDPS ? 0xDBu : 0xEFu)
                                              : (ins->op == MI_X64_ANDPS ? 0x54u : 0x57u);
                if (pool_w == 64u) {
                    emit_evex(ctx, 1u, 1u, 2u, false, d, v, 0u, 0u);
                } else if (d >= 16u || v >= 16u) {
                    emit_evex(ctx, 1u, 0u, pool_w == 32u ? 1u : 0u, false, d, v, 0u, 0u);
                } else if (pool_w == 32u || use_vex || is_imm3) {
                    emit_vex3(ctx, 1u, 0u, pool_w == 32u, false, d, v, 0u, 0u);
                } else {
                    emit_rex(ctx, false, d, 0u, 0u, false);
                    b1(ctx, 0x0Fu);
                }
                b1(ctx, op2);
                b1(ctx, (uint8_t)(((d & 7u) << 3u) | 5u));
                uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
                pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym, PIR_REL_X64_PC32, 0);
                return true;
            }
            bool is_3r = (ins->op_count == 3u);
            uint32_t v = is_3r ? rnum(ins->ops[1].u.preg) : d;
            uint32_t s = is_3r ? rnum(ins->ops[2].u.preg)
                               : rnum(ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
            uint8_t op2 = (w == 64u) ? (ins->op == MI_X64_ANDPS ? 0xDBu : 0xEFu)
                                     : (ins->op == MI_X64_ANDPS ? 0x54u : 0x57u);
            enc_vec_rr(ctx, w, use_vex || is_3r, 1u, w == 64u ? 1u : 0u, false, op2, d, v, s);
            return true;
        }

        case MI_X64_MOV_G2X: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (d >= 16u) {
                emit_evex(ctx, 1u, 1u, 0u, w > 4u, d, 0u, 0u, s);
                b1(ctx, 0x6Eu); emit_modrm_reg(ctx, d, s);
            } else if (use_vex) {
                emit_vex3(ctx, 1u, 1u, false, w > 4u, d, 0u, 0u, s);
                b1(ctx, 0x6Eu); emit_modrm_reg(ctx, d, s);
            } else {
                b1(ctx, 0x66u);
                emit_rex(ctx, w > 4u, d, 0u, s, false);
                b1(ctx, 0x0Fu); b1(ctx, 0x6Eu);
                emit_modrm_reg(ctx, d, s);
            }
            return true;
        }

        case MI_X64_MOV_X2G: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (s >= 16u) {
                emit_evex(ctx, 1u, 1u, 0u, w > 4u, s, 0u, 0u, d);
                b1(ctx, 0x7Eu); emit_modrm_reg(ctx, s, d);
            } else if (use_vex) {
                emit_vex3(ctx, 1u, 1u, false, w > 4u, s, 0u, 0u, d);
                b1(ctx, 0x7Eu); emit_modrm_reg(ctx, s, d);
            } else {
                b1(ctx, 0x66u);
                emit_rex(ctx, w > 4u, s, 0u, d, false);
                b1(ctx, 0x0Fu); b1(ctx, 0x7Eu);
                emit_modrm_reg(ctx, s, d);
            }
            return true;
        }

        case MI_X64_VPBROADCAST: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            uint8_t op = (ins->aux_width == 1u) ? 0x78u
                       : (ins->aux_width == 2u) ? 0x79u
                       : (ins->aux_width == 4u) ? 0x58u : 0x59u;
            if (w == 64u || d >= 16u || s >= 16u) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                /* EVEX.{128,256,512}.66.0F38.W{0|1} op /r (W=1 for vpbroadcastq, W=0 for b/w/d) */
                emit_evex(ctx, 2u, 1u, ll, ins->aux_width == 8u, d, 0u, 0u, s);
            } else {
                /* VEX.{128,256}.66.0F38.W0 op /r */
                emit_vex3(ctx, 2u, 1u, w == 32u, false, d, 0u, 0u, s);
            }
            b1(ctx, op); emit_modrm_reg(ctx, d, s);
            return true;
        }

        case MI_X64_VPOPCNT: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
            /* EVEX.{128,256,512}.66.0F38.W{0|1} 55 /r */
            emit_evex(ctx, 2u, 1u, ll, ins->aux_width == 8u, d, 0u, 0u, s);
            b1(ctx, 0x55u);
            emit_modrm_reg(ctx, d, s);
            return true;
        }

        case MI_X64_ROUNDSS:
        case MI_X64_ROUNDSD: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            bool is_sd = (ins->op == MI_X64_ROUNDSD);
            uint8_t op = is_sd ? 0x0Bu : 0x0Au;
            if (d >= 16u || s >= 16u) {
                /* EVEX vrndscaless/vrndscalesd (AVX-512F; vroundss/sd are VEX-only) */
                emit_evex(ctx, 3u, 1u, 0u, is_sd, d, s, 0u, s);
            } else if (use_vex) {
                emit_vex3(ctx, 3u, 1u, false, false, d, s, 0u, s);
            } else {
                if (d != s) {
                    enc_vec_rr(ctx, 16u, false, 1u, 0u, false, 0x57u, d, d, d); /* xorps d, d */
                }
                b1(ctx, 0x66u);
                emit_rex(ctx, false, d, 0u, s, false);
                b1(ctx, 0x0Fu); b1(ctx, 0x3Au);
            }
            b1(ctx, op);
            emit_modrm_reg(ctx, d, s);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VFMADD213:
        case MI_X64_VFMADD213_RM:
        case MI_X64_VFMADD213_RM_IDX: {
            static const uint8_t FMA_BASE[3] = { 0xA8u, 0xB8u, 0x98u };
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            bool is_scalar = (w == 4u || (w == 8u && ins->aux_width == 8u));
            bool W = (ins->aux_width == 8u);
            uint32_t sign = ins->aux_id & 3u;
            uint32_t form = (ins->aux_id >> 2u) & 3u;
            if (form >= 3u) form = 0u;
            uint8_t op = (uint8_t)(FMA_BASE[form] + sign * 2u + (is_scalar ? 1u : 0u));
            if (ins->op == MI_X64_VFMADD213) {
                uint32_t s2 = rnum(ins->ops[2].u.preg);
                if (w == 64u || d >= 16u || s1 >= 16u || s2 >= 16u) {
                    uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                    emit_evex(ctx, 2u, 1u, ll, W, d, s1, 0u, s2);
                } else {
                    emit_vex3(ctx, 2u, 1u, w == 32u, W, d, s1, 0u, s2);
                }
                b1(ctx, op); emit_modrm_reg(ctx, d, s2);
            } else {
                bool is_bcast = ((ins->aux_lane2 & 0x80u) != 0u);
                X64Mem m = (ins->op == MI_X64_VFMADD213_RM)
                    ? mem_op(&ins->ops[2], ins->ops[3].u.imm)
                    : mem_bidx(ins->ops[2].u.preg, ins->ops[3].u.preg,
                               (uint8_t)(ins->aux_lane2 & 3u), ins->ops[4].u.imm);
                if (w == 64u || d >= 16u || s1 >= 16u || is_bcast) {
                    uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                    int32_t dscale = (is_scalar || is_bcast) ? (W ? 8 : 4)
                                   : (w == 64u ? 64 : w == 32u ? 32 : 16);
                    emit_evex_k(ctx, 2u, 1u, ll, W, d, s1,
                                m.has_idx ? m.idx : 0u, m.has_base ? m.base : 0u,
                                0u, false, is_bcast);
                    b1(ctx, op);
                    emit_modrm_mem_scaled(ctx, d, &m, dscale);
                } else {
                    emit_vex3(ctx, 2u, 1u, w == 32u, W, d, s1,
                              m.has_idx ? m.idx : 0u, m.has_base ? m.base : 0u);
                    b1(ctx, op);
                    emit_modrm_mem(ctx, d, &m);
                }
            }
            return true;
        }

        case MI_X64_VPSLLV:
        case MI_X64_VPSRLV:
        case MI_X64_VPSRAV: {
            uint32_t d   = rnum(ins->ops[0].u.preg);
            uint32_t s   = rnum(ins->ops[1].u.preg);
            uint32_t cnt = rnum(ins->ops[2].u.preg);
            bool W = (ins->aux_width == 8u);
            uint8_t op = (ins->op == MI_X64_VPSLLV) ? 0x47u
                       : (ins->op == MI_X64_VPSRLV) ? 0x45u : 0x46u;
            if (w == 64u || d >= 16u || s >= 16u || cnt >= 16u) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_evex(ctx, 2u, 1u, ll, W, d, s, 0u, cnt);
            } else {
                emit_vex3(ctx, 2u, 1u, w == 32u, W, d, s, 0u, cnt);
            }
            b1(ctx, op); emit_modrm_reg(ctx, d, cnt);
            return true;
        }

        case MI_X64_ADDSS: case MI_X64_ADDSD:
        case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD:
        case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PSUBUSB: case MI_X64_PSUBUSW:
        case MI_X64_PMULLW: case MI_X64_PMULHW: case MI_X64_PMULHUW: case MI_X64_PMADDWD:
        case MI_X64_VPMULLD: case MI_X64_VPMULLQ:
        case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD: case MI_X64_PCMPEQQ:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD: case MI_X64_PCMPGTQ:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKHWD: case MI_X64_PUNPCKLDQ:
        case MI_X64_PUNPCKLQDQ: case MI_X64_PUNPCKHQDQ:
        case MI_X64_UNPCKLPS: case MI_X64_UNPCKHPS:
        case MI_X64_PACKSSWB: case MI_X64_PACKSSDW:
        case MI_X64_PMAXUB: case MI_X64_PMINUB:
        case MI_X64_PMAXUW: case MI_X64_PMINUW:
        case MI_X64_PMAXUD: case MI_X64_PMINUD:
        case MI_X64_PMINSB: case MI_X64_PMAXSB:
        case MI_X64_PMINSW: case MI_X64_PMAXSW:
        case MI_X64_PMINSD: case MI_X64_PMAXSD:
        case MI_X64_MINPS:  case MI_X64_MAXPS:
        case MI_X64_MINPD:  case MI_X64_MAXPD:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ: {
            bool is_3op = (ins->op_count == 3u);
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = is_3op ? rnum(ins->ops[2].u.preg)
                                : rnum(ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
            if (ins->op == MI_X64_PCMPEQD && ins->op_count == 1u && (w == 64u || d >= 16u)) {
                /* vpternlogd {xmm,ymm,zmm}D, D, D, 0xff */
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_evex(ctx, 3u, 1u, ll, false, d, d, 0u, d);
                b1(ctx, 0x25u); emit_modrm_reg(ctx, d, d); b1(ctx, 0xFFu);
                return true;
            }
            uint8_t pp = 0u; /* 0=none, 1=66, 2=F3, 3=F2 */
            uint8_t mm = 1u; /* 1=0F, 2=0F38 */
            uint8_t op = 0u;
            bool is_unary   = false;
            bool evex_w     = false;
            bool force_evex = false;
            switch ((unsigned)ins->op) {
                case MI_X64_ADDSS:      pp = 2u; op = 0x58u; break;
                case MI_X64_ADDSD:      pp = 3u; op = 0x58u; evex_w = true; break;
                case MI_X64_SUBSS:      pp = 2u; op = 0x5Cu; break;
                case MI_X64_SUBSD:      pp = 3u; op = 0x5Cu; evex_w = true; break;
                case MI_X64_MULSS:      pp = 2u; op = 0x59u; break;
                case MI_X64_MULSD:      pp = 3u; op = 0x59u; evex_w = true; break;
                case MI_X64_DIVSS:      pp = 2u; op = 0x5Eu; break;
                case MI_X64_DIVSD:      pp = 3u; op = 0x5Eu; evex_w = true; break;
                case MI_X64_SQRTSS:     pp = 2u; op = 0x51u; break;
                case MI_X64_SQRTSD:     pp = 3u; op = 0x51u; evex_w = true; break;
                case MI_X64_UCOMISS:    pp = 0u; op = 0x2Eu; break;
                case MI_X64_UCOMISD:    pp = 1u; op = 0x2Eu; evex_w = true; break;
                case MI_X64_CVTSS2SD:   pp = 2u; op = 0x5Au; break;
                case MI_X64_CVTSD2SS:   pp = 3u; op = 0x5Au; evex_w = true; break;
                case MI_X64_PADDB:      pp = 1u; op = 0xFCu; break;
                case MI_X64_PADDW:      pp = 1u; op = 0xFDu; break;
                case MI_X64_PADDD:      pp = 1u; op = 0xFEu; break;
                case MI_X64_PADDQ:      pp = 1u; op = 0xD4u; evex_w = true; break;
                case MI_X64_PSUBB:      pp = 1u; op = 0xF8u; break;
                case MI_X64_PSUBW:      pp = 1u; op = 0xF9u; break;
                case MI_X64_PSUBD:      pp = 1u; op = 0xFAu; break;
                case MI_X64_PSUBQ:      pp = 1u; op = 0xFBu; evex_w = true; break;
                case MI_X64_PSUBUSB:    pp = 1u; op = 0xD8u; break;
                case MI_X64_PSUBUSW:    pp = 1u; op = 0xD9u; break;
                case MI_X64_PMULLW:     pp = 1u; op = 0xD5u; break;
                case MI_X64_PMULHW:     pp = 1u; op = 0xE5u; break;
                case MI_X64_PMULHUW:    pp = 1u; op = 0xE4u; break;
                case MI_X64_PMADDWD:    pp = 1u; op = 0xF5u; break;
                case MI_X64_VPMULLD:    pp = 1u; mm = 2u; op = 0x40u; break;
                case MI_X64_VPMULLQ:    pp = 1u; mm = 2u; op = 0x40u; evex_w = true; force_evex = true; break;
                case MI_X64_PAND:       pp = 1u; op = 0xDBu; break;
                case MI_X64_POR:        pp = 1u; op = 0xEBu; break;
                case MI_X64_PXOR:       pp = 1u; op = 0xEFu; break;
                case MI_X64_PANDN:      pp = 1u; op = 0xDFu; break;
                case MI_X64_ADDPS:      pp = 0u; op = 0x58u; break;
                case MI_X64_ADDPD:      pp = 1u; op = 0x58u; evex_w = true; break;
                case MI_X64_SUBPS:      pp = 0u; op = 0x5Cu; break;
                case MI_X64_SUBPD:      pp = 1u; op = 0x5Cu; evex_w = true; break;
                case MI_X64_MULPS:      pp = 0u; op = 0x59u; break;
                case MI_X64_MULPD:      pp = 1u; op = 0x59u; evex_w = true; break;
                case MI_X64_DIVPS:      pp = 0u; op = 0x5Eu; break;
                case MI_X64_DIVPD:      pp = 1u; op = 0x5Eu; evex_w = true; break;
                case MI_X64_PCMPEQB:    pp = 1u; op = 0x74u; break;
                case MI_X64_PCMPEQW:    pp = 1u; op = 0x75u; break;
                case MI_X64_PCMPEQD:    pp = 1u; op = 0x76u; break;
                case MI_X64_PCMPEQQ:    pp = 1u; mm = 2u; op = 0x29u; evex_w = true; break;
                case MI_X64_PCMPGTB:    pp = 1u; op = 0x64u; break;
                case MI_X64_PCMPGTW:    pp = 1u; op = 0x65u; break;
                case MI_X64_PCMPGTD:    pp = 1u; op = 0x66u; break;
                case MI_X64_PCMPGTQ:    pp = 1u; mm = 2u; op = 0x37u; evex_w = true; break;
                case MI_X64_PUNPCKLBW:  pp = 1u; op = 0x60u; break;
                case MI_X64_PUNPCKLWD:  pp = 1u; op = 0x61u; break;
                case MI_X64_PUNPCKHWD:  pp = 1u; op = 0x69u; break;
                case MI_X64_PUNPCKLDQ:  pp = 1u; op = 0x62u; break;
                case MI_X64_PUNPCKLQDQ: pp = 1u; op = 0x6Cu; evex_w = true; break;
                case MI_X64_PUNPCKHQDQ: pp = 1u; op = 0x6Du; evex_w = true; break;
                case MI_X64_UNPCKLPS:   pp = 0u; op = 0x14u; break;
                case MI_X64_UNPCKHPS:   pp = 0u; op = 0x15u; break;
                case MI_X64_PACKSSWB:   pp = 1u; op = 0x63u; break;
                case MI_X64_PACKSSDW:   pp = 1u; op = 0x6Bu; break;
                case MI_X64_PMAXUB:     pp = 1u; op = 0xDEu; break;
                case MI_X64_PMINUB:     pp = 1u; op = 0xDAu; break;
                case MI_X64_PMAXUW:     pp = 1u; mm = 2u; op = 0x3Eu; break;
                case MI_X64_PMINUW:     pp = 1u; mm = 2u; op = 0x3Au; break;
                case MI_X64_PMAXUD:     pp = 1u; mm = 2u; op = 0x3Fu; break;
                case MI_X64_PMINUD:     pp = 1u; mm = 2u; op = 0x3Bu; break;
                case MI_X64_PMINSB:     pp = 1u; mm = 2u; op = 0x38u; break;
                case MI_X64_PMAXSB:     pp = 1u; mm = 2u; op = 0x3Cu; break;
                case MI_X64_PMINSW:     pp = 1u;          op = 0xEAu; break;
                case MI_X64_PMAXSW:     pp = 1u;          op = 0xEEu; break;
                case MI_X64_PMINSD:     pp = 1u; mm = 2u; op = 0x39u; break;
                case MI_X64_PMAXSD:     pp = 1u; mm = 2u; op = 0x3Du; break;
                case MI_X64_MINPS:      pp = 0u;          op = 0x5Du; break;
                case MI_X64_MAXPS:      pp = 0u;          op = 0x5Fu; break;
                case MI_X64_MINPD:      pp = 1u;          op = 0x5Du; evex_w = true; break;
                case MI_X64_MAXPD:      pp = 1u;          op = 0x5Fu; evex_w = true; break;
                case MI_X64_CVTDQ2PS:   pp = 0u; op = 0x5Bu; is_unary = true; break;
                case MI_X64_CVTTPS2DQ:  pp = 2u; op = 0x5Bu; is_unary = true; break;
                default: return false;
            }
            bool is_scalar_un = (ins->op == MI_X64_SQRTSS || ins->op == MI_X64_SQRTSD ||
                                 ins->op == MI_X64_CVTSS2SD || ins->op == MI_X64_CVTSD2SS);
            if (!use_vex && w <= 16u && is_scalar_un && ins->op_count >= 2u && d != s) {
                enc_vec_rr(ctx, 16u, false, 1u, 0u, false, 0x57u, d, d, d); /* xorps d, d */
            }
            bool is_2op = is_unary || ins->op == MI_X64_UCOMISS || ins->op == MI_X64_UCOMISD;
            uint32_t vvvv = is_3op ? rnum(ins->ops[1].u.preg)
                                   : (is_2op ? 0u : (is_scalar_un ? s : d));
            if ((d >= 16u || vvvv >= 16u || s >= 16u) &&
                (ins->op == MI_X64_PCMPEQB || ins->op == MI_X64_PCMPEQW ||
                 ins->op == MI_X64_PCMPEQD || ins->op == MI_X64_PCMPEQQ ||
                 ins->op == MI_X64_PCMPGTB || ins->op == MI_X64_PCMPGTW ||
                 ins->op == MI_X64_PCMPGTD || ins->op == MI_X64_PCMPGTQ)) {
                /* EVEX integer compares write k1; materialize full vector mask via vpmovm2*. */
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                bool is_bw = (ins->op == MI_X64_PCMPEQB || ins->op == MI_X64_PCMPGTB ||
                              ins->op == MI_X64_PCMPEQW || ins->op == MI_X64_PCMPGTW);
                bool is_wq = (ins->op == MI_X64_PCMPEQW || ins->op == MI_X64_PCMPGTW ||
                              ins->op == MI_X64_PCMPEQQ || ins->op == MI_X64_PCMPGTQ);
                emit_evex(ctx, mm, 1u, ll, evex_w, 1u, vvvv, 0u, s);
                b1(ctx, op); emit_modrm_reg(ctx, 1u, s);
                emit_evex(ctx, 2u, 2u, ll, is_wq, d, 0u, 0u, 1u);
                b1(ctx, is_bw ? 0x28u : 0x38u); emit_modrm_reg(ctx, d, 1u);
                return true;
            }
            if (force_evex) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_evex(ctx, mm, pp, ll, evex_w, d, vvvv, 0u, s);
                b1(ctx, op);
                emit_modrm_reg(ctx, d, s);
                return true;
            }
            enc_vec_rr(ctx, w, use_vex || is_3op, mm, pp, evex_w, op, d, vvvv, s);
            return true;
        }

        case MI_X64_PSLLW_I:
        case MI_X64_PSLLD_I:
        case MI_X64_PSLLQ_I:
        case MI_X64_PSRLW_I:
        case MI_X64_PSRLD_I:
        case MI_X64_PSRLQ_I:
        case MI_X64_PSRAW_I:
        case MI_X64_PSRAD_I: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = (ins->op_count >= 2u) ? rnum(ins->ops[1].u.preg) : d;
            bool is_w = (ins->op == MI_X64_PSLLW_I || ins->op == MI_X64_PSRLW_I || ins->op == MI_X64_PSRAW_I);
            bool is_q = (ins->op == MI_X64_PSLLQ_I || ins->op == MI_X64_PSRLQ_I);
            uint8_t op = is_w ? 0x71u : (is_q ? 0x73u : 0x72u);
            uint32_t ext = (ins->op == MI_X64_PSLLW_I || ins->op == MI_X64_PSLLD_I || ins->op == MI_X64_PSLLQ_I) ? 6u
                         : (ins->op == MI_X64_PSRLW_I || ins->op == MI_X64_PSRLD_I || ins->op == MI_X64_PSRLQ_I) ? 2u
                         : 4u;
            if (w == 64u || d >= 16u || s >= 16u) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_evex(ctx, 1u, 1u, ll, is_q, 0u, d, 0u, s);
            } else if (w == 32u || use_vex || ins->op_count >= 2u) {
                emit_vex3(ctx, 1u, 1u, w == 32u, false, 0u, d, 0u, s);
            } else {
                b1(ctx, 0x66u);
                emit_rex(ctx, false, 0u, 0u, s, false);
                b1(ctx, 0x0Fu);
            }
            b1(ctx, op);
            emit_modrm_reg(ctx, ext, s);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_CVTSI2SS:
        case MI_X64_CVTSI2SD: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            enc_vec_rr(ctx, 16u, use_vex, 1u, 0u, false, 0x57u, d, d, d); /* [v]xorps d, [d,] d */
            if (d >= 16u) {
                emit_evex(ctx, 1u, ins->op == MI_X64_CVTSI2SS ? 2u : 3u, 0u,
                          ins->aux_width > 4u, d, d, 0u, s);
                b1(ctx, 0x2Au); emit_modrm_reg(ctx, d, s);
                return true;
            }
            if (use_vex) {
                emit_vex3(ctx, 1u, ins->op == MI_X64_CVTSI2SS ? 2u : 3u, false,
                          ins->aux_width > 4u, d, d, 0u, s);
                b1(ctx, 0x2Au); emit_modrm_reg(ctx, d, s);
                return true;
            }
            b1(ctx, ins->op == MI_X64_CVTSI2SS ? 0xF3u : 0xF2u);
            emit_rex(ctx, ins->aux_width > 4u, d, 0u, s, false);
            b1(ctx, 0x0Fu); b1(ctx, 0x2Au);
            emit_modrm_reg(ctx, d, s);
            return true;
        }

        case MI_X64_CVTTSS2SI:
        case MI_X64_CVTTSD2SI: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (s >= 16u) {
                emit_evex(ctx, 1u, ins->op == MI_X64_CVTTSS2SI ? 2u : 3u, 0u,
                          w > 4u, d, 0u, 0u, s);
                b1(ctx, 0x2Cu); emit_modrm_reg(ctx, d, s);
                return true;
            }
            if (use_vex) {
                emit_vex3(ctx, 1u, ins->op == MI_X64_CVTTSS2SI ? 2u : 3u, false,
                          w > 4u, d, 0u, 0u, s);
                b1(ctx, 0x2Cu); emit_modrm_reg(ctx, d, s);
                return true;
            }
            b1(ctx, ins->op == MI_X64_CVTTSS2SI ? 0xF3u : 0xF2u);
            emit_rex(ctx, w > 4u, d, 0u, s, false);
            b1(ctx, 0x0Fu); b1(ctx, 0x2Cu);
            emit_modrm_reg(ctx, d, s);
            return true;
        }

        case MI_X64_CMPPS:
        case MI_X64_CMPPD:
        case MI_X64_SHUFPS: {
            bool is_3op = (ins->op_count == 3u);
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t v = is_3op ? rnum(ins->ops[1].u.preg) : d;
            uint32_t s = rnum(ins->ops[is_3op ? 2u : 1u].u.preg);
            if ((ins->op == MI_X64_CMPPS || ins->op == MI_X64_CMPPD) &&
                (d >= 16u || v >= 16u || s >= 16u)) {
                bool is_pd = (ins->op == MI_X64_CMPPD);
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_evex(ctx, 1u, is_pd ? 1u : 0u, ll, is_pd, 1u, v, 0u, s);
                b1(ctx, 0xC2u); emit_modrm_reg(ctx, 1u, s); b1(ctx, ins->aux_width);
                emit_evex(ctx, 2u, 2u, ll, is_pd, d, 0u, 0u, 1u);
                b1(ctx, 0x38u); emit_modrm_reg(ctx, d, 1u);
                return true;
            }
            uint8_t op = (ins->op == MI_X64_SHUFPS) ? 0xC6u : 0xC2u;
            enc_vec_rr(ctx, w, use_vex || is_3op, 1u, ins->op == MI_X64_CMPPD ? 1u : 0u, false, op, d, v, s);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_PBLENDVB: {
            uint32_t d    = rnum(ins->ops[0].u.preg);
            uint32_t fv   = rnum(ins->ops[1].u.preg);
            uint32_t tv   = rnum(ins->ops[2].u.preg);
            uint32_t mask = rnum(ins->ops[3].u.preg);
            if (ins->aux_id == 1u) {
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                if (d == mask) {
                    emit_evex(ctx, 3u, 1u, ll, false, d, tv, 0u, fv);
                    b1(ctx, 0x25u); emit_modrm_reg(ctx, d, fv); b1(ctx, 0xCAu);
                } else if (d == tv) {
                    emit_evex(ctx, 3u, 1u, ll, false, d, mask, 0u, fv);
                    b1(ctx, 0x25u); emit_modrm_reg(ctx, d, fv); b1(ctx, 0xE2u);
                } else {
                    if (d != fv) {
                        if (ll == 0u) enc_vec_rr(ctx, 16u, true, 1u, 0u, false, 0x28u, d, 0u, fv);
                        else          enc_vec_rr(ctx, w,   true, 1u, 2u, false, 0x6Fu, d, 0u, fv);
                    }
                    emit_evex(ctx, 3u, 1u, ll, false, d, mask, 0u, tv);
                    b1(ctx, 0x25u); emit_modrm_reg(ctx, d, tv); b1(ctx, 0xB8u);
                }
                return true;
            }
            /* VEX.NDS.{128,256}.66.0F3A.W0 4C /r /is4 */
            emit_vex3(ctx, 3u, 1u, w == 32u, false, d, fv, 0u, tv);
            b1(ctx, 0x4Cu);
            emit_modrm_reg(ctx, d, tv);
            b1(ctx, (uint8_t)((mask & 0xFu) << 4u));
            return true;
        }

        case MI_X64_VPCMP_MASK: {
            if (w == 4u || w == 8u) {
                /* Scalar FP AVX-512 compare/kmovw-to-k1 and masked vmovss/vmovsd ({k1} / {k1}{z}). */
                if (ins->aux_lane2 == 3u) {
                    /* VEX.L0.0F.W0 92 /r : kmovw k1, r32 (AVX-512F) */
                    uint32_t s = rnum(ins->ops[0].u.preg);
                    if ((s & 8u) == 0u) {
                        b1(ctx, 0xC5u); b1(ctx, 0xF8u);
                    } else {
                        emit_vex3(ctx, 1u, 0u, false, false, 1u, 0u, 0u, s);
                    }
                    b1(ctx, 0x92u); emit_modrm_reg(ctx, 1u, s);
                    return true;
                }
                bool is_f64 = (w == 8u);
                uint8_t pp = is_f64 ? 3u : 2u; /* F2=sd, F3=ss */
                if (ins->aux_lane2 == 1u) {
                    /* EVEX.LIG.{F3,F2}.0F.W{0,1} C2 /r ib : vcmp{ss,sd} k1, s1, s2, imm8 */
                    uint32_t s1 = rnum(ins->ops[0].u.preg);
                    uint32_t s2 = rnum(ins->ops[1].u.preg);
                    emit_evex(ctx, 1u, pp, 0u, is_f64, 1u, s1, 0u, s2);
                    b1(ctx, 0xC2u); emit_modrm_reg(ctx, 1u, s2); b1(ctx, ins->aux_width);
                    return true;
                }
                if (ins->aux_lane2 == 2u) {
                    /* EVEX.LIG.{F3,F2}.0F.W{0,1} 10 /r : vmov{ss,sd} dst{k1}, dst, tv */
                    uint32_t d  = rnum(ins->ops[0].u.preg);
                    uint32_t tv = rnum(ins->ops[1].u.preg);
                    emit_evex_k(ctx, 1u, pp, 0u, is_f64, d, d, 0u, tv, 1u, false, false);
                    b1(ctx, 0x10u); emit_modrm_reg(ctx, d, tv);
                    return true;
                }
                if (ins->aux_lane2 == 4u) {
                    /* EVEX.LIG.{F3,F2}.0F.W{0,1} 10 /r : vmov{ss,sd} dst{k1}{z}, tv, tv */
                    uint32_t d  = rnum(ins->ops[0].u.preg);
                    uint32_t tv = rnum(ins->ops[1].u.preg);
                    emit_evex_k(ctx, 1u, pp, 0u, is_f64, d, tv, 0u, tv, 1u, true, false);
                    b1(ctx, 0x10u); emit_modrm_reg(ctx, d, tv);
                    return true;
                }
            }
            uint32_t kind = (ins->aux_id < 10u) ? ins->aux_id : 2u;
            uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
            static const uint8_t C_MM[10] = { 3u, 3u, 3u, 3u, 3u, 3u, 3u, 3u, 1u, 1u };
            static const uint8_t C_PP[10] = { 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 0u, 1u };
            static const uint8_t C_W[10]  = { 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u };
            static const uint8_t C_OP[10] = { 0x3Fu, 0x3Fu, 0x1Fu, 0x1Fu, 0x3Eu, 0x3Eu, 0x1Eu, 0x1Eu, 0xC2u, 0xC2u };
            if (ins->aux_lane2 == 1u) {
                /* Compare to k1 only: ops[0]=s1, ops[1]=s2 */
                uint32_t s1 = rnum(ins->ops[0].u.preg);
                uint32_t s2 = rnum(ins->ops[1].u.preg);
                emit_evex(ctx, C_MM[kind], C_PP[kind], ll, C_W[kind] != 0u, 1u, s1, 0u, s2);
                b1(ctx, C_OP[kind]); emit_modrm_reg(ctx, 1u, s2); b1(ctx, ins->aux_width);
                return true;
            }
            if (ins->aux_lane2 == 2u) {
                /* Masked merge dst{k1}, tv: ops[0]=dst, ops[1]=tv */
                static const uint8_t G_PP[10] = { 3u, 3u, 1u, 1u, 3u, 3u, 1u, 1u, 0u, 1u };
                static const uint8_t G_W[10]  = { 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u };
                static const uint8_t G_OP[10] = { 0x6Fu, 0x6Fu, 0x6Fu, 0x6Fu, 0x6Fu, 0x6Fu, 0x6Fu, 0x6Fu, 0x28u, 0x28u };
                uint32_t d  = rnum(ins->ops[0].u.preg);
                uint32_t tv = rnum(ins->ops[1].u.preg);
                emit_evex_k(ctx, 1u, G_PP[kind], ll, G_W[kind] != 0u, d, 0u, 0u, tv, 1u, false, false);
                b1(ctx, G_OP[kind]); emit_modrm_reg(ctx, d, tv);
                return true;
            }
            bool is_3op = (ins->op_count == 3u);
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = is_3op ? rnum(ins->ops[1].u.preg) : d;
            uint32_t s2 = rnum(ins->ops[is_3op ? 2u : 1u].u.preg);
            /* 1. vcmp{ps,pd} / vpcmp{b,w,d,q,ub,uw,ud,uq} k1, s1, s2, imm8 */
            emit_evex(ctx, C_MM[kind], C_PP[kind], ll, C_W[kind] != 0u, 1u, s1, 0u, s2);
            b1(ctx, C_OP[kind]); emit_modrm_reg(ctx, 1u, s2); b1(ctx, ins->aux_width);
            /* 2. vpmovm2{b,w,d,q} d, k1 */
            static const uint8_t M_W[10]  = { 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u };
            static const uint8_t M_OP[10] = { 0x28u, 0x28u, 0x38u, 0x38u, 0x28u, 0x28u, 0x38u, 0x38u, 0x38u, 0x38u };
            emit_evex(ctx, 2u, 2u, ll, M_W[kind] != 0u, d, 0u, 0u, 1u);
            b1(ctx, M_OP[kind]); emit_modrm_reg(ctx, d, 1u);
            return true;
        }

        case MI_X64_PSHUFD:
        case MI_X64_VPSHUFLW:
        case MI_X64_VPSHUFHW: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            uint8_t pp = (ins->op == MI_X64_PSHUFD)   ? 1u
                       : (ins->op == MI_X64_VPSHUFLW) ? 3u : 2u; /* 66=d, F2=lw, F3=hw */
            enc_vec_rr(ctx, w, use_vex, 1u, pp, false, 0x70u, d, 0u, s);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VPMOVX: {
            static const uint8_t PMOV_OP[12] = {
                0x30u, 0x20u, 0x33u, 0x23u, 0x35u, 0x25u,
                0x31u, 0x21u, 0x34u, 0x24u, 0x32u, 0x22u
            };
            uint32_t kind = (ins->aux_id < 12u) ? ins->aux_id : 0u;
            enc_vec_rr(ctx, w, true, 2u, 1u, false, PMOV_OP[kind],
                       rnum(ins->ops[0].u.preg), 0u, rnum(ins->ops[1].u.preg));
            return true;
        }

        case MI_X64_VPMOV_TRUNC: {
            static const uint8_t PMOVT_OP[6] = {
                0x30u, 0x33u, 0x35u, 0x31u, 0x34u, 0x32u
            };
            uint32_t kind = (ins->aux_id < 6u) ? ins->aux_id : 0u;
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            /* EVEX.512.F3.0F38.W0 op /r (MR: reg=src zmm, rm=dst ymm/xmm) */
            emit_evex(ctx, 2u, 2u, 2u, false, s, 0u, 0u, d);
            b1(ctx, PMOVT_OP[kind]);
            emit_modrm_reg(ctx, s, d);
            return true;
        }

        case MI_X64_VEXTRACTI128: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (d >= 16u || s >= 16u) {
                /* EVEX.256.66.0F3A.W0 39 /r ib (vextracti32x4 xmm, ymm, imm8; MR: reg=s, rm=d) */
                emit_evex(ctx, 3u, 1u, 1u, false, s, 0u, 0u, d);
            } else {
                /* VEX.256.66.0F3A.W0 39 /r ib (vextracti128 xmm, ymm, imm8; MR: reg=s, rm=d) */
                emit_vex3(ctx, 3u, 1u, true, false, s, 0u, 0u, d);
            }
            b1(ctx, 0x39u);
            emit_modrm_reg(ctx, s, d);
            b1(ctx, (uint8_t)(ins->aux_width & 1u));
            return true;
        }

        case MI_X64_VINSERTI128: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            uint32_t s2 = rnum(ins->ops[2].u.preg);
            if (d >= 16u || s1 >= 16u || s2 >= 16u) {
                /* EVEX.256.66.0F3A.W0 38 /r ib (vinserti32x4 ymm, ymm, xmm, imm8; RVM) */
                emit_evex(ctx, 3u, 1u, 1u, false, d, s1, 0u, s2);
            } else {
                /* VEX.256.66.0F3A.W0 38 /r ib (vinserti128 ymm, ymm, xmm, imm8; RVM) */
                emit_vex3(ctx, 3u, 1u, true, false, d, s1, 0u, s2);
            }
            b1(ctx, 0x38u);
            emit_modrm_reg(ctx, d, s2);
            b1(ctx, (uint8_t)(ins->aux_width & 1u));
            return true;
        }

        case MI_X64_VPINSR: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            uint32_t gp = rnum(ins->ops[2].u.preg);
            uint8_t eb  = ins->aux_lane2;
            uint8_t mm  = (eb == 2u) ? 1u : 3u; /* 0F for vpinsrw, 0F3A for b/d/q */
            uint8_t op  = (eb == 1u) ? 0x20u : (eb == 2u) ? 0xC4u : 0x22u;
            bool W      = (eb == 8u);
            if (d >= 16u || s1 >= 16u) {
                emit_evex(ctx, mm, 1u, 0u, W, d, s1, 0u, gp);
            } else {
                emit_vex3(ctx, mm, 1u, false, W, d, s1, 0u, gp);
            }
            b1(ctx, op);
            emit_modrm_reg(ctx, d, gp);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VPBLENDD: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            uint32_t s2 = rnum(ins->ops[2].u.preg);
            if (w == 64u || d >= 16u || s1 >= 16u || s2 >= 16u) {
                /* VPBLENDD is VEX-only; lower high-reg/512b form to mov r11d + kmovw k1 + vpblendmd. */
                uint8_t ll = (w == 64u) ? 2u : (w == 32u) ? 1u : 0u;
                emit_rex(ctx, false, 0u, 0u, 11u, false);
                b1(ctx, (uint8_t)(0xB8u | (11u & 7u)));
                b4(ctx, (uint32_t)ins->aux_width);
                /* VEX.L0.NP.0F.W0 92 /r (kmovw k1, r11d) */
                emit_vex3(ctx, 1u, 0u, false, false, 1u, 0u, 0u, 11u);
                b1(ctx, 0x92u);
                emit_modrm_reg(ctx, 1u, 11u);
                emit_evex_k(ctx, 2u, 1u, ll, false, d, s1, 0u, s2, 1u, false, false);
                b1(ctx, 0x64u);
                emit_modrm_reg(ctx, d, s2);
                return true;
            }
            /* VEX.{128,256}.66.0F3A.W0 02 /r ib */
            emit_vex3(ctx, 3u, 1u, w == 32u, false, d, s1, 0u, s2);
            b1(ctx, 0x02u);
            emit_modrm_reg(ctx, d, s2);
            b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VPERM2I128: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            uint32_t s2 = rnum(ins->ops[2].u.preg);
            if (d >= 16u || s1 >= 16u || s2 >= 16u) {
                /* EVEX vshufi64x2 ymmD, ymmA, ymmB, simm (AVX-512F+VL; vperm2i128 is VEX-only) */
                uint8_t imm = ins->aux_width;
                uint8_t lo_sel = imm & 3u;
                uint8_t hi_sel = (imm >> 4u) & 3u;
                uint32_t ra = (lo_sel >= 2u) ? s2 : s1;
                uint32_t rb = (hi_sel >= 2u) ? s2 : s1;
                uint8_t simm = (uint8_t)((lo_sel & 1u) | ((hi_sel & 1u) << 1u));
                emit_evex(ctx, 3u, 1u, 1u, true, d, ra, 0u, rb);
                b1(ctx, 0x43u); emit_modrm_reg(ctx, d, rb); b1(ctx, simm);
                return true;
            }
            emit_vex3(ctx, 3u, 1u, true, false, d, s1, 0u, s2);
            b1(ctx, 0x46u); emit_modrm_reg(ctx, d, s2); b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VPERMQ: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            if (w == 64u || d >= 16u || s >= 16u) {
                emit_evex(ctx, 3u, 1u, w == 64u ? 2u : 1u, true, d, 0u, 0u, s);
            } else {
                emit_vex3(ctx, 3u, 1u, true, true, d, 0u, 0u, s);
            }
            b1(ctx, 0x00u); emit_modrm_reg(ctx, d, s); b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VSHUFI64X2: {
            uint32_t d  = rnum(ins->ops[0].u.preg);
            uint32_t s1 = rnum(ins->ops[1].u.preg);
            uint32_t s2 = rnum(ins->ops[2].u.preg);
            emit_evex(ctx, 3u, 1u, w == 64u ? 2u : 1u, true, d, s1, 0u, s2);
            b1(ctx, 0x43u); emit_modrm_reg(ctx, d, s2); b1(ctx, ins->aux_width);
            return true;
        }

        case MI_X64_VZEROUPPER: {
            b1(ctx, 0xC5u); b1(ctx, 0xF8u); b1(ctx, 0x77u);
            return true;
        }

        case MI_VEC_MUL: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            enc_vec_rr(ctx, 16u, use_vex, 1u, 1u, true, 0xF4u, d, d, rnum(ins->ops[1].u.preg));
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t s = rnum(ins->ops[1].u.preg);
            uint8_t pp = 0u, op2 = 0u;
            bool is_2op = false;
            bool evex_w = false;
            switch ((PirVecCvtKind)ins->aux_id) {
                case PIR_VCVT_FPEXT_S2D:   pp = 0u; op2 = 0x5Au; is_2op = true; break; /* cvtps2pd */
                case PIR_VCVT_FPTRUNC_D2S: pp = 1u; op2 = 0x5Au; is_2op = true; evex_w = true; break; /* cvtpd2ps */
                case PIR_VCVT_TRUNC_W2H:   pp = 1u; op2 = 0x6Bu; break;                /* packssdw */
                case PIR_VCVT_TRUNC_H2B:   pp = 1u; op2 = 0x63u; break;                /* packsswb */
                case PIR_VCVT_NONE:
                case PIR_VCVT_SEXT_B2H: case PIR_VCVT_SEXT_H2W: case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H: case PIR_VCVT_ZEXT_H2W: case PIR_VCVT_ZEXT_W2D:
                case PIR_VCVT_TRUNC_D2W:
                case PIR_VCVT_SITOFP_W2S: case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_SITOFP_D2D: case PIR_VCVT_UITOFP_D2D:
                case PIR_VCVT_FPTOSI_S2W: case PIR_VCVT_FPTOUI_S2W:
                case PIR_VCVT_FPTOSI_D2D: case PIR_VCVT_FPTOUI_D2D:
                    return false;
            }
            if (op2 == 0u) return false;
            enc_vec_rr(ctx, 16u, use_vex, 1u, pp, evex_w, op2, d, is_2op ? 0u : d, s);
            return true;
        }

        case MI_VEC_SAR:
        case MI_VEC_SHL:
        case MI_VEC_SHR: {
            uint32_t d   = rnum(ins->ops[0].u.preg);
            uint8_t  imm = (uint8_t)((uint64_t)ins->ops[1].u.imm & 0xFFu);
            uint8_t  op2 = 0u;
            uint32_t ext = 0u;
            if (ins->op == MI_VEC_SAR) {
                if (ins->arr == MARR_8H)      { op2 = 0x71u; ext = 4u; } /* psraw */
                else if (ins->arr == MARR_4S) { op2 = 0x72u; ext = 4u; } /* psrad */
                else return false;
            } else if (ins->op == MI_VEC_SHL) {
                if (ins->arr == MARR_16B)     { op2 = 0x73u; ext = 7u; } /* pslldq */
                else if (ins->arr == MARR_8H) { op2 = 0x71u; ext = 6u; } /* psllw */
                else if (ins->arr == MARR_4S) { op2 = 0x72u; ext = 6u; } /* pslld */
                else return false;
            } else {
                if (ins->arr == MARR_16B)     { op2 = 0x73u; ext = 3u; } /* psrldq */
                else return false;
            }
            if (d >= 16u) {
                emit_evex(ctx, 1u, 1u, 0u, false, 0u, d, 0u, d);
                b1(ctx, op2);
                emit_modrm_reg(ctx, ext, d);
                b1(ctx, imm);
                return true;
            }
            if (use_vex) {
                emit_vex3(ctx, 1u, 1u, false, false, 0u, d, 0u, d);
                b1(ctx, op2);
                emit_modrm_reg(ctx, ext, d);
                b1(ctx, imm);
                return true;
            }
            b1(ctx, 0x66u);
            emit_rex(ctx, false, 0u, 0u, d, false);
            b1(ctx, 0x0Fu);
            b1(ctx, op2);
            emit_modrm_reg(ctx, ext, d);
            b1(ctx, imm);
            return true;
        }

        /* ---- Control Flow ---- */

        case MI_X64_JMP:
            enc_jmp_block(ctx, x64_redir(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_X64_JCC:
            enc_jcc_block(ctx, ins->ops[0].u.cond, x64_redir(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_X64_CALL: {
            if (ins->aux_id > 0u) return false; /* Unwind landing-pad LSDA requires asm path */
            uint32_t sym_idx = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            b1(ctx, 0xE8u);
            uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
            pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_PLT32, 0);
            return true;
        }

        case MI_X64_CALL_IND: {
            if (ins->aux_id > 0u) return false; /* Unwind landing-pad LSDA requires asm path */
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (r >= 8u) b1(ctx, 0x41u);
            b1(ctx, 0xFFu); emit_modrm_reg(ctx, 2u, r);
            return true;
        }

        case MI_X64_TAIL_JMP: {
            uint32_t sym_idx = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            b1(ctx, 0xE9u);
            uint64_t pos = x64_pos(ctx); b4(ctx, 0u);
            pir_obj_add_reloc(obj, ctx->cur_sec, pos, sym_idx, PIR_REL_X64_PLT32, 0);
            return true;
        }

        case MI_X64_TAIL_JMP_IND: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (r >= 8u) b1(ctx, 0x41u);
            b1(ctx, 0xFFu); emit_modrm_reg(ctx, 4u, r);
            return true;
        }

        case MI_X64_SWITCH_TBL: {
            uint32_t vr   = rnum(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t idx_r = 10u; /* r10 */
            if (jt->min_val == 0) {
                idx_r = vr;
            } else if (jt->min_val != INT32_MIN &&
                       jt->min_val >= INT32_MIN && jt->min_val <= INT32_MAX) {
                X64Mem m = mem_bd(ins->ops[0].u.preg, -jt->min_val);
                emit_rex_mem(ctx, true, 10u, &m, false);
                b1(ctx, 0x8Du); emit_modrm_mem(ctx, 10u, &m);
            } else if (jt->min_val >= INT32_MIN && jt->min_val <= INT32_MAX) {
                enc_mov_rr(ctx, 8u, 10u, vr);
                enc_alu_ri(ctx, 5u, 8u, 10u, jt->min_val);
            } else {
                emit_rex(ctx, true, 0u, 0u, 11u, false);
                b1(ctx, (uint8_t)(0xB8u | (11u & 7u))); b8(ctx, (uint64_t)jt->min_val);
                enc_mov_rr(ctx, 8u, 10u, vr);
                enc_alu_rr(ctx, 0x28u, 0x29u, 8u, 10u, 11u);
            }
            if (!jt->skip_bounds_check) {
                enc_alu_ri(ctx, 7u, 8u, idx_r, (int64_t)(jt->num_entries - 1u));
                enc_jcc_block(ctx, MCOND_HI, x64_redir(ctx, jt->default_blk));
            }
            /* lea r11, [rip + JT_jtid] (resolved in-section via X64_FIX_JT_RIP!) */
            emit_rex(ctx, true, 11u, 0u, 0u, false);
            b1(ctx, 0x8Du); b1(ctx, (uint8_t)(((11u & 7u) << 3u) | 5u));
            uint64_t jt_rip_pos = x64_pos(ctx); b4(ctx, 0u);
            x64_add_fixup(ctx, X64_FIX_JT_RIP, jt_rip_pos, jtid, 0u);
            /* movsxd r10, dword ptr [r11 + idx_r*4] */
            X64Mem jtm = { true, 11u, true, idx_r, 2u, 0, false, NULL, 0u };
            enc_gp_load(ctx, 10u, &jtm, 4u, true, true);
            /* add r10, r11; jmp r10 */
            enc_alu_rr(ctx, 0x00u, 0x01u, 8u, 10u, 11u);
            b1(ctx, 0x41u); b1(ctx, 0xFFu); emit_modrm_reg(ctx, 4u, 10u);
            return true;
        }

        case MI_X64_RET:
            b1(ctx, 0xC3u);
            return true;

        case MI_X64_UD2:
            b1(ctx, 0x0Fu); b1(ctx, 0x0Bu);
            return true;

        default:
            return false;
    }
}

/* Align executable code in cur_sec using canonical Intel/AMD multi-byte NOPs (1..9 bytes). */
static void x64_align_code_nops(X64EncCtx *ctx, uint32_t align) {
    if (align <= 1u) return;
    PirObjSec *s = &ctx->base.obj->secs[ctx->cur_sec];
    if (align > s->align) s->align = align;
    uint64_t mask = (uint64_t)align - 1u;
    uint64_t rem  = s->len & mask;
    if (rem == 0u) return;
    uint64_t pad = (uint64_t)align - rem;
    static const uint8_t N1[1] = { 0x90u };
    static const uint8_t N2[2] = { 0x66u, 0x90u };
    static const uint8_t N3[3] = { 0x0Fu, 0x1Fu, 0x00u };
    static const uint8_t N4[4] = { 0x0Fu, 0x1Fu, 0x40u, 0x00u };
    static const uint8_t N5[5] = { 0x0Fu, 0x1Fu, 0x44u, 0x00u, 0x00u };
    static const uint8_t N6[6] = { 0x66u, 0x0Fu, 0x1Fu, 0x44u, 0x00u, 0x00u };
    static const uint8_t N7[7] = { 0x0Fu, 0x1Fu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u };
    static const uint8_t N8[8] = { 0x0Fu, 0x1Fu, 0x84u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    static const uint8_t N9[9] = { 0x66u, 0x0Fu, 0x1Fu, 0x84u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    static const uint8_t *const NOPS[9] = { N1, N2, N3, N4, N5, N6, N7, N8, N9 };
    while (pad > 0u) {
        uint64_t chunk = (pad > 9u) ? 9u : pad;
        pir_obj_emit_bytes(ctx->base.obj, ctx->cur_sec, NOPS[chunk - 1u], chunk);
        pad -= chunk;
    }
}

/* ---- PirCodeEmitter vtable callbacks for x86-64 Direct Object Emission ---- */

static bool x64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    X64EncCtx *ctx = (X64EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec = pir_obj_begin_func_section(obj, fn, false, 16u);
    uint64_t fn_start = x64_pos(ctx);
    uint32_t fn_sym = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec, fn_start, 0u,
                                         pir_obj_bind_from_linkage(fn->linkage), PIR_SYM_FUNC);

    uint32_t nblks = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;
    pir_obj_fixup_clear(&ctx->fixups);
    pir_obj_const_pool_clear(&ctx->fp_pool);

    /* Identify loop-header blocks for 16B (SSE2) / 32B (VEX) multi-byte NOP alignment. */
    const uint32_t loop_align = pir_x64_use_vex(ctx->base.target) ? 32u : 16u;
    bool *is_loop_hdr = (bool *)calloc((size_t)nblks + 1u, sizeof(bool));
    if (!is_loop_hdr) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_X64_JMP || ins->op == MI_X64_JCC) {
                uint32_t dst = x64_redir(ctx, ins->ops[ins->op == MI_X64_JCC ? 1u : 0u].u.block_id);
                if (dst > 0u && dst <= b) is_loop_hdr[dst] = true;
            }
        }
    }

    uint64_t *blk_off = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    if (nblks && !blk_off) abort();

    bool ok = true;
    for (uint32_t b = 0u; b < nblks && ok; ++b) {
        if (blk_skip[b]) continue;
        if (b > 0u && is_loop_hdr[b]) {
            x64_align_code_nops(ctx, loop_align);
        }
        blk_off[b] = x64_pos(ctx);
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t nl = next_live ? next_live[b] : nblks;
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (j + 2u == blk->insts.len &&
                ins->op == MI_X64_JCC &&
                blk->insts.data[j + 1u].op == MI_X64_JMP) {
                uint32_t tdst = x64_redir(ctx, ins->ops[1].u.block_id);
                uint32_t fdst = x64_redir(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (tdst == nl) {
                    if (fdst != nl) {
                        enc_jcc_block(ctx, pir_asm_invert_cond(ins->ops[0].u.cond), fdst);
                    }
                    break;
                }
                if (fdst == b && tdst != b) {
                    enc_jcc_block(ctx, pir_asm_invert_cond(ins->ops[0].u.cond), b);
                    enc_jmp_block(ctx, tdst);
                    break;
                }
            }
            if (ins->op == MI_X64_JMP && x64_redir(ctx, ins->ops[0].u.block_id) == nl) {
                continue;
            }
            ok = x64_encode_inst(ctx, mf, ins);
        }
    }

    /* Emit PC-relative switch jump tables right after function in text section */
    uint64_t *jt_offs = mf->jtables.len ? (uint64_t *)calloc(mf->jtables.len, sizeof(uint64_t)) : NULL;
    if (mf->jtables.len && !jt_offs) abort();
    for (uint32_t j = 0u; j < mf->jtables.len && ok; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        pir_obj_sec_align(obj, ctx->cur_sec, 4u);
        uint64_t jt_base = x64_pos(ctx);
        jt_offs[j] = jt_base;
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            uint32_t dst = x64_redir(ctx, jt->targets[k]);
            uint64_t ep  = x64_pos(ctx);
            b4(ctx, 0u);
            x64_add_fixup(ctx, X64_FIX_JT_ENTRY, ep, dst, jt_base);
        }
    }

    /* Resolve intra-function branch & jump-table fixups with strict 32-bit range checks */
    for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
        const PirObjFixup *fx = &ctx->fixups.data[fi];
        if ((X64FixKind)fx->kind == X64_FIX_REL32) {
            int64_t rel64 = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 4u);
            if (rel64 < INT32_MIN || rel64 > INT32_MAX) { ok = false; break; }
            pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, (uint32_t)(int32_t)rel64);
        } else if ((X64FixKind)fx->kind == X64_FIX_JT_RIP) {
            int64_t rel64 = (int64_t)jt_offs[fx->target] - (int64_t)(fx->pos + 4u);
            if (rel64 < INT32_MIN || rel64 > INT32_MAX) { ok = false; break; }
            pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, (uint32_t)(int32_t)rel64);
        } else if ((X64FixKind)fx->kind == X64_FIX_JT_ENTRY) {
            int64_t delta64 = (int64_t)blk_off[fx->target] - (int64_t)fx->aux;
            if (delta64 < INT32_MIN || delta64 > INT32_MAX) { ok = false; break; }
            pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, (uint32_t)(int32_t)delta64);
        }
    }

    pir_obj_set_sym_size(obj, fn_sym, x64_pos(ctx) - fn_start);

    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->fp_pool);
    free(jt_offs);
    free(blk_off);
    free(is_loop_hdr);
    ctx->blk_redir = NULL;
    free(next_live);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

void pir_x64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    X64EncCtx *ctx = (X64EncCtx *)calloc(1u, sizeof(X64EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, x64_obj_emit_function);
}

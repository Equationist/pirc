/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa (32-bit Little-Endian, Call0 ABI, soft-float, dc232b / ESP32) Direct
 * ELF32 Machine-Code Encoder.
 *
 * Emits 24-bit Little-Endian Xtensa Call0 machine code directly into PirObj
 * (EM_XTENSA = 94, ELF32 LE SHT_RELA, e_flags = 0x300), placing each function's
 * deduplicated 4-byte-aligned backward literal pool immediately before the
 * 4-byte-aligned function entry point (within the 256 KiB backward reach of
 * l32r), and emitting 4-byte-aligned switch jump tables in .rodata.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Xtensa ELF32 SHT_RELA relocation types (R_XTENSA_32 = 1 via PIR_REL_ABS32) */
#define R_XTENSA_SLOT0_OP       20u

/* Xtensa ELF header flags: EF_XTENSA_XT_INSN (0x100) | EF_XTENSA_XT_LIT (0x200) */
#define EF_XTENSA_DEFAULT       0x300u

/* Fixed 24-bit Xtensa Call0 instructions */
#define XT_INSN_ILL             0x000000u
#define XT_INSN_RET             0x000080u
#define XT_INSN_MEMW            0x0020C0u
#define XT_INSN_NOP             0x0020F0u
#define XT_INSN_CALL0           0x000005u
#define XT_INSN_J               0x000006u

/* Conditional branch sub-opcodes (r field in op0=7 B<cc> format) */
#define XT_BR_EQ                1u
#define XT_BR_LT                2u
#define XT_BR_LTU               3u
#define XT_BR_NE                9u
#define XT_BR_GE                10u
#define XT_BR_GEU               11u

/* Zero-comparison branch sub-opcodes (m field in op0=6, n=1 B<cc>Z format) */
#define XT_BRZ_EQ               0u
#define XT_BRZ_NE               1u
#define XT_BRZ_LT               2u
#define XT_BRZ_GE               3u

/* Load/store sub-opcodes (r field in RRI8 format) */
#define XT_MEM_L8UI             0u
#define XT_MEM_L16UI            1u
#define XT_MEM_L32I             2u
#define XT_MEM_S8I              4u
#define XT_MEM_S16I             5u
#define XT_MEM_S32I             6u
#define XT_MEM_L16SI            9u

typedef struct {
    uint8_t *data;
    uint64_t len;
    uint64_t cap;
} XtByteBuf;

typedef enum {
    XT_LIT_CONST = 0,
    XT_LIT_SYM,
} XtLitKind;

typedef struct {
    XtLitKind kind;
    uint32_t  val;
    uint32_t  sym_idx;
    int64_t   addend;
} XtLitEntry;

typedef struct {
    uint64_t body_pos;
    uint32_t lit_id;
    uint32_t rt;
} XtLitRef;

typedef enum {
    XT_FIX_J = 0,
    XT_FIX_BCC,
    XT_FIX_BCCZ,
} XtFixKind;

typedef struct {
    XtFixKind kind;
    uint64_t  body_pos;
    uint32_t  target_b;
} XtFixup;

typedef struct {
    uint64_t body_pos;
    uint32_t sym_idx;
    uint32_t elf_r_type;
    int64_t  addend;
} XtBodyReloc;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 direct_bcc;
    bool                 direct_bccz;

    XtByteBuf            body;

    XtLitEntry          *lits;
    uint32_t             lit_len;
    uint32_t             lit_cap;

    XtLitRef            *lit_refs;
    uint32_t             lit_ref_len;
    uint32_t             lit_ref_cap;

    XtFixup             *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;

    XtBodyReloc         *relocs;
    uint32_t             reloc_len;
    uint32_t             reloc_cap;

    uint32_t            *jt_syms;
    uint32_t             jt_count;
} XtEncCtx;

/* =========================================================================
 * Byte Buffer & Low-Level Xtensa 24-bit Instruction Encoders
 * ========================================================================= */

static void buf_reserve(XtByteBuf *b, uint64_t extra) {
    uint64_t need = b->len + extra;
    if (need <= b->cap) return;
    uint64_t nc = b->cap ? b->cap * 2u : 256u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, (size_t)nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void buf_u24(XtByteBuf *b, uint32_t w) {
    buf_reserve(b, 3u);
    b->data[b->len++] = (uint8_t)(w & 0xFFu);
    b->data[b->len++] = (uint8_t)((w >> 8u) & 0xFFu);
    b->data[b->len++] = (uint8_t)((w >> 16u) & 0xFFu);
}

static uint32_t buf_read_u24(const XtByteBuf *b, uint64_t pos) {
    const uint8_t *p = b->data + pos;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u);
}

static void buf_patch_u24(XtByteBuf *b, uint64_t pos, uint32_t w) {
    uint8_t *p = b->data + pos;
    p[0] = (uint8_t)(w & 0xFFu);
    p[1] = (uint8_t)((w >> 8u) & 0xFFu);
    p[2] = (uint8_t)((w >> 16u) & 0xFFu);
}

static uint32_t rnum(MPReg r) {
    return (uint32_t)r & 15u;
}

static uint32_t redir_blk(const XtEncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_sec_pos(const XtEncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static uint32_t xt_rrr(uint32_t op2, uint32_t op1, uint32_t r, uint32_t s, uint32_t t) {
    return ((op2 & 15u) << 20u) | ((op1 & 15u) << 16u) |
           ((r & 15u) << 12u) | ((s & 15u) << 8u) | ((t & 15u) << 4u);
}

static uint32_t xt_rri8(uint32_t imm8, uint32_t r, uint32_t s, uint32_t t) {
    return ((imm8 & 0xFFu) << 16u) | ((r & 15u) << 12u) |
           ((s & 15u) << 8u) | ((t & 15u) << 4u) | 2u;
}

static void emit_u24(XtEncCtx *ctx, uint32_t w) {
    buf_u24(&ctx->body, w);
}

static void emit_mov(XtEncCtx *ctx, MPReg d, MPReg s) {
    uint32_t rs = rnum(s);
    emit_u24(ctx, xt_rrr(2u, 0u, rnum(d), rs, rs));
}

static void emit_add(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(8u, 0u, rnum(d), rnum(s), rnum(t)));
}

static void emit_sub(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(12u, 0u, rnum(d), rnum(s), rnum(t)));
}

static void emit_and(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(1u, 0u, rnum(d), rnum(s), rnum(t)));
}

static void emit_or(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(2u, 0u, rnum(d), rnum(s), rnum(t)));
}

static void emit_xor(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(3u, 0u, rnum(d), rnum(s), rnum(t)));
}

static void emit_neg(XtEncCtx *ctx, MPReg d, MPReg t) {
    emit_u24(ctx, xt_rrr(6u, 0u, rnum(d), 0u, rnum(t)));
}

static void emit_mull(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(8u, 2u, rnum(d), rnum(s), rnum(t)));
}

static void emit_quou(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(12u, 2u, rnum(d), rnum(s), rnum(t)));
}

static void emit_quos(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(13u, 2u, rnum(d), rnum(s), rnum(t)));
}

static void emit_remu(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(14u, 2u, rnum(d), rnum(s), rnum(t)));
}

static void emit_rems(XtEncCtx *ctx, MPReg d, MPReg s, MPReg t) {
    emit_u24(ctx, xt_rrr(15u, 2u, rnum(d), rnum(s), rnum(t)));
}

static void emit_ssl(XtEncCtx *ctx, MPReg s) {
    emit_u24(ctx, xt_rrr(4u, 0u, 1u, rnum(s), 0u));
}

static void emit_ssr(XtEncCtx *ctx, MPReg s) {
    emit_u24(ctx, xt_rrr(4u, 0u, 0u, rnum(s), 0u));
}

static void emit_sll(XtEncCtx *ctx, MPReg d, MPReg s) {
    emit_u24(ctx, xt_rrr(10u, 1u, rnum(d), rnum(s), 0u));
}

static void emit_srl(XtEncCtx *ctx, MPReg d, MPReg t) {
    emit_u24(ctx, xt_rrr(9u, 1u, rnum(d), 0u, rnum(t)));
}

static void emit_sra(XtEncCtx *ctx, MPReg d, MPReg t) {
    emit_u24(ctx, xt_rrr(11u, 1u, rnum(d), 0u, rnum(t)));
}

static void emit_slli(XtEncCtx *ctx, MPReg d, MPReg s, uint32_t sa) {
    uint32_t e = 32u - sa;
    emit_u24(ctx, xt_rrr((e >> 4u) & 1u, 1u, rnum(d), rnum(s), e & 15u));
}

static void emit_srli(XtEncCtx *ctx, MPReg d, MPReg t, uint32_t sa) {
    emit_u24(ctx, xt_rrr(4u, 1u, rnum(d), sa & 15u, rnum(t)));
}

static void emit_srai(XtEncCtx *ctx, MPReg d, MPReg t, uint32_t sa) {
    emit_u24(ctx, xt_rrr(2u | ((sa >> 4u) & 1u), 1u, rnum(d), sa & 15u, rnum(t)));
}

static void emit_extui(XtEncCtx *ctx, MPReg d, MPReg t, uint32_t sa, uint32_t mk) {
    emit_u24(ctx, xt_rrr((mk - 1u) & 15u, 4u | ((sa >> 4u) & 1u),
                         rnum(d), sa & 15u, rnum(t)));
}

static void emit_movi(XtEncCtx *ctx, MPReg t, int32_t imm12) {
    uint32_t u = (uint32_t)imm12;
    emit_u24(ctx, xt_rri8(u & 0xFFu, 10u, (u >> 8u) & 15u, rnum(t)));
}

static void emit_addi(XtEncCtx *ctx, MPReg t, MPReg s, int32_t imm8) {
    emit_u24(ctx, xt_rri8((uint32_t)imm8 & 0xFFu, 12u, rnum(s), rnum(t)));
}

static void emit_addmi(XtEncCtx *ctx, MPReg t, MPReg s, int32_t imm16) {
    emit_u24(ctx, xt_rri8(((uint32_t)imm16 >> 8u) & 0xFFu, 13u, rnum(s), rnum(t)));
}

static void emit_ldst(XtEncCtx *ctx, uint32_t subop, uint32_t shift,
                      MPReg reg, MPReg base, uint32_t disp) {
    emit_u24(ctx, xt_rri8((disp >> shift) & 0xFFu, subop, rnum(base), rnum(reg)));
}

static void emit_callx0(XtEncCtx *ctx, MPReg s) {
    emit_u24(ctx, (rnum(s) << 8u) | (12u << 4u));
}

static void emit_jx(XtEncCtx *ctx, MPReg s) {
    emit_u24(ctx, (rnum(s) << 8u) | (10u << 4u));
}

static void emit_bcc_imm(XtEncCtx *ctx, uint32_t br_r, MPReg s, MPReg t, int32_t imm8) {
    uint32_t w = (((uint32_t)imm8 & 0xFFu) << 16u) | ((br_r & 15u) << 12u)
               | (rnum(s) << 8u) | (rnum(t) << 4u) | 7u;
    emit_u24(ctx, w);
}

static void emit_bccz_imm(XtEncCtx *ctx, uint32_t br_m, MPReg s, int32_t imm12) {
    uint32_t w = (((uint32_t)imm12 & 0xFFFu) << 12u) | (rnum(s) << 8u)
               | ((br_m & 3u) << 6u) | (1u << 4u) | 6u;
    emit_u24(ctx, w);
}

/* =========================================================================
 * Literal Pool, Fixup, and Relocation Recording
 * ========================================================================= */

static uint32_t add_lit_const(XtEncCtx *ctx, uint32_t val) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (ctx->lits[i].kind == XT_LIT_CONST && ctx->lits[i].val == val) return i;
    }
    if (ctx->lit_len == ctx->lit_cap) {
        uint32_t nc = ctx->lit_cap ? ctx->lit_cap * 2u : 16u;
        XtLitEntry *nl = (XtLitEntry *)realloc(ctx->lits, (size_t)nc * sizeof(XtLitEntry));
        if (!nl) abort();
        ctx->lits    = nl;
        ctx->lit_cap = nc;
    }
    uint32_t id = ctx->lit_len++;
    ctx->lits[id].kind    = XT_LIT_CONST;
    ctx->lits[id].val     = val;
    ctx->lits[id].sym_idx = 0u;
    ctx->lits[id].addend  = 0;
    return id;
}

static uint32_t add_lit_sym(XtEncCtx *ctx, uint32_t sym_idx, int64_t addend) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (ctx->lits[i].kind == XT_LIT_SYM &&
            ctx->lits[i].sym_idx == sym_idx &&
            ctx->lits[i].addend == addend) {
            return i;
        }
    }
    if (ctx->lit_len == ctx->lit_cap) {
        uint32_t nc = ctx->lit_cap ? ctx->lit_cap * 2u : 16u;
        XtLitEntry *nl = (XtLitEntry *)realloc(ctx->lits, (size_t)nc * sizeof(XtLitEntry));
        if (!nl) abort();
        ctx->lits    = nl;
        ctx->lit_cap = nc;
    }
    uint32_t id = ctx->lit_len++;
    ctx->lits[id].kind    = XT_LIT_SYM;
    ctx->lits[id].val     = 0u;
    ctx->lits[id].sym_idx = sym_idx;
    ctx->lits[id].addend  = addend;
    return id;
}

static void emit_l32r_id(XtEncCtx *ctx, MPReg dst, uint32_t lit_id) {
    if (ctx->lit_ref_len == ctx->lit_ref_cap) {
        uint32_t nc = ctx->lit_ref_cap ? ctx->lit_ref_cap * 2u : 32u;
        XtLitRef *nr = (XtLitRef *)realloc(ctx->lit_refs, (size_t)nc * sizeof(XtLitRef));
        if (!nr) abort();
        ctx->lit_refs    = nr;
        ctx->lit_ref_cap = nc;
    }
    uint32_t rt = rnum(dst);
    XtLitRef *ref = &ctx->lit_refs[ctx->lit_ref_len++];
    ref->body_pos = ctx->body.len;
    ref->lit_id   = lit_id;
    ref->rt       = rt;
    emit_u24(ctx, (rt << 4u) | 1u);
}

static void emit_l32r_const(XtEncCtx *ctx, MPReg dst, uint32_t val) {
    emit_l32r_id(ctx, dst, add_lit_const(ctx, val));
}

static void emit_l32r_sym(XtEncCtx *ctx, MPReg dst, uint32_t sym_idx, int64_t addend) {
    emit_l32r_id(ctx, dst, add_lit_sym(ctx, sym_idx, addend));
}

static void add_fixup(XtEncCtx *ctx, XtFixKind kind, uint64_t body_pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        XtFixup *nf = (XtFixup *)realloc(ctx->fixups, (size_t)nc * sizeof(XtFixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    XtFixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->body_pos = body_pos;
    fx->target_b = target_b;
}

static void add_body_reloc(XtEncCtx *ctx, uint64_t body_pos, uint32_t sym_idx,
                           uint32_t elf_r_type, int64_t addend) {
    if (ctx->reloc_len == ctx->reloc_cap) {
        uint32_t nc = ctx->reloc_cap ? ctx->reloc_cap * 2u : 16u;
        XtBodyReloc *nr = (XtBodyReloc *)realloc(ctx->relocs, (size_t)nc * sizeof(XtBodyReloc));
        if (!nr) abort();
        ctx->relocs    = nr;
        ctx->reloc_cap = nc;
    }
    XtBodyReloc *rl = &ctx->relocs[ctx->reloc_len++];
    rl->body_pos   = body_pos;
    rl->sym_idx    = sym_idx;
    rl->elf_r_type = elf_r_type;
    rl->addend     = addend;
}

static void emit_j_blk(XtEncCtx *ctx, uint32_t target_b) {
    add_fixup(ctx, XT_FIX_J, ctx->body.len, target_b);
    emit_u24(ctx, XT_INSN_J);
}

static void emit_bcc_blk(XtEncCtx *ctx, uint32_t br_r, MPReg s, MPReg t, uint32_t target_b) {
    add_fixup(ctx, XT_FIX_BCC, ctx->body.len, target_b);
    emit_bcc_imm(ctx, br_r, s, t, 0);
}

static void emit_bccz_blk(XtEncCtx *ctx, uint32_t br_m, MPReg s, uint32_t target_b) {
    add_fixup(ctx, XT_FIX_BCCZ, ctx->body.len, target_b);
    emit_bccz_imm(ctx, br_m, s, 0);
}

/* =========================================================================
 * Compound Helpers (100% Parity with xtensa_asm.c)
 * ========================================================================= */

static void emit_li32(XtEncCtx *ctx, MPReg dst, uint32_t val) {
    int32_t s32 = (int32_t)val;
    if (s32 >= -2048 && s32 <= 2047) {
        emit_movi(ctx, dst, s32);
        return;
    }
    emit_l32r_const(ctx, dst, val);
}

static void emit_add_imm32(XtEncCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) emit_mov(ctx, dst, src);
        return;
    }
    if (s32 >= -128 && s32 <= 127) {
        emit_addi(ctx, dst, src, s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32512 && ((uint32_t)s32 & 255u) == 0u) {
        emit_addmi(ctx, dst, src, s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32639) {
        int32_t hi = (int32_t)((uint32_t)(s32 + 128) & ~255u);
        int32_t lo = s32 - hi;
        if (hi >= -32768 && hi <= 32512 && lo >= -128 && lo <= 127) {
            emit_addmi(ctx, XT_ASM_TMP, src, hi);
            emit_addi(ctx, dst, XT_ASM_TMP, lo);
            return;
        }
    }
    emit_li32(ctx, XT_ASM_TMP, (uint32_t)s32);
    emit_add(ctx, dst, src, XT_ASM_TMP);
}

/* =========================================================================
 * MIR Instruction Encoding
 * ========================================================================= */

static bool encode_inst(XtEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_mov(ctx, d, s);
            return true;
        }

        case MI_RV32_SYM_ADDR:
        case MI_RV32_TLS_ADDR: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            emit_l32r_sym(ctx, ins->ops[0].u.preg, sym, ins->ops[1].u.sym.offset);
            return true;
        }

        case MI_RV32_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint32_t subop, sh;
            if (ins->width == 1u) {
                subop = XT_MEM_L8UI;
                sh    = 0u;
            } else if (ins->width == 2u) {
                subop = ins->is_signed ? XT_MEM_L16SI : XT_MEM_L16UI;
                sh    = 1u;
            } else {
                subop = XT_MEM_L32I;
                sh    = 2u;
            }
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (fits) {
                emit_ldst(ctx, subop, sh, dst, base, (uint32_t)disp);
            } else {
                emit_add_imm32(ctx, XT_ASM_TMP, base, disp);
                emit_ldst(ctx, subop, sh, dst, XT_ASM_TMP, 0u);
            }
            if (ins->width == 1u && ins->is_signed) {
                emit_slli(ctx, dst, dst, 24u);
                emit_srai(ctx, dst, dst, 24u);
            }
            return true;
        }

        case MI_RV32_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint32_t subop, sh;
            if (ins->width == 1u) {
                subop = XT_MEM_S8I;
                sh    = 0u;
            } else if (ins->width == 2u) {
                subop = XT_MEM_S16I;
                sh    = 1u;
            } else {
                subop = XT_MEM_S32I;
                sh    = 2u;
            }
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (fits) {
                emit_ldst(ctx, subop, sh, src, base, (uint32_t)disp);
            } else {
                emit_add_imm32(ctx, XT_ASM_TMP, base, disp);
                emit_ldst(ctx, subop, sh, src, XT_ASM_TMP, 0u);
            }
            return true;
        }

        case MI_RV32_ADD:
            emit_add(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return true;

        case MI_RV32_SUB:
            emit_sub(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_MUL:
            emit_mull(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_DIV:
            emit_quos(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_DIVU:
            emit_quou(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_REM:
            emit_rems(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_REMU:
            emit_remu(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_AND:
            emit_and(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_OR:
            emit_or(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_XOR:
            emit_xor(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_ANDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t mask = (uint32_t)ins->ops[2].u.imm;
            if (mask == 0u) {
                emit_movi(ctx, d, 0);
                return true;
            }
            if (mask == 0xFFFFFFFFu) {
                if (d != s) emit_mov(ctx, d, s);
                return true;
            }
            if (mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u) {
                uint32_t k = 0u, m = mask;
                while (m != 0u) { k++; m >>= 1u; }
                emit_extui(ctx, d, s, 0u, k);
                return true;
            }
            emit_li32(ctx, XT_ASM_TMP, mask);
            emit_and(ctx, d, s, XT_ASM_TMP);
            return true;
        }

        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (imm == 0u) {
                if (d != s) emit_mov(ctx, d, s);
                return true;
            }
            emit_li32(ctx, XT_ASM_TMP, imm);
            if (ins->op == MI_RV32_ORI) emit_or(ctx, d, s, XT_ASM_TMP);
            else                        emit_xor(ctx, d, s, XT_ASM_TMP);
            return true;
        }

        case MI_RV32_SLL:
            emit_ssl(ctx, ins->ops[2].u.preg);
            emit_sll(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SRL:
            emit_ssr(ctx, ins->ops[2].u.preg);
            emit_srl(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SRA:
            emit_ssr(ctx, ins->ops[2].u.preg);
            emit_sra(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SLLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else {
                emit_slli(ctx, d, s, sh);
            }
            return true;
        }

        case MI_RV32_SRLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 1u && sh != 0u) {
                /* 32-bit rotate right: (s >> sh) | (s << (32 - sh)), using a8 as tmp. */
                if (sh <= 15u) {
                    emit_srli(ctx, XT_ASM_TMP, s, sh);
                } else {
                    emit_extui(ctx, XT_ASM_TMP, s, sh, 32u - sh);
                }
                emit_slli(ctx, d, s, 32u - sh);
                emit_or(ctx, d, d, XT_ASM_TMP);
                return true;
            }
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else if (sh <= 15u) {
                emit_srli(ctx, d, s, sh);
            } else {
                emit_extui(ctx, d, s, sh, 32u - sh);
            }
            return true;
        }

        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else {
                emit_srai(ctx, d, s, sh);
            }
            return true;
        }

        case MI_RV32_SLT:
        case MI_RV32_SLTU: {
            uint32_t br_r = (ins->op == MI_RV32_SLT) ? XT_BR_LT : XT_BR_LTU;
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (d != a && d != b) {
                emit_movi(ctx, d, 1);
                emit_bcc_imm(ctx, br_r, a, b, 2); /* skip 3B movi: (pc+6)-(pc+4)=2 */
                emit_movi(ctx, d, 0);
            } else {
                emit_movi(ctx, XT_ASM_TMP, 1);
                emit_bcc_imm(ctx, br_r, a, b, 2); /* skip 3B movi: (pc+6)-(pc+4)=2 */
                emit_movi(ctx, XT_ASM_TMP, 0);
                emit_mov(ctx, d, XT_ASM_TMP);
            }
            return true;
        }

        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ: {
            uint32_t br_m = (ins->op == MI_RV32_SEQZ) ? XT_BRZ_EQ : XT_BRZ_NE;
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                emit_movi(ctx, d, 1);
                emit_bccz_imm(ctx, br_m, s, 2); /* skip 3B movi: (pc+6)-(pc+4)=2 */
                emit_movi(ctx, d, 0);
            } else {
                emit_movi(ctx, XT_ASM_TMP, 1);
                emit_bccz_imm(ctx, br_m, s, 2); /* skip 3B movi: (pc+6)-(pc+4)=2 */
                emit_movi(ctx, XT_ASM_TMP, 0);
                emit_mov(ctx, d, XT_ASM_TMP);
            }
            return true;
        }

        case MI_RV32_FENCE:
            emit_u24(ctx, XT_INSN_MEMW);
            return true;

        case MI_RV32_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            uint32_t ld_op = (ins->width == 1u) ? XT_MEM_L8UI
                           : (ins->width == 2u) ? XT_MEM_L16UI : XT_MEM_L32I;
            uint32_t st_op = (ins->width == 1u) ? XT_MEM_S8I
                           : (ins->width == 2u) ? XT_MEM_S16I : XT_MEM_S32I;
            uint32_t sh    = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u : 2u;
            emit_u24(ctx, XT_INSN_MEMW);
            emit_ldst(ctx, ld_op, sh, d, p, 0u);
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: emit_mov(ctx, XT_ASM_TMP, v); break;
                case PIR_RMW_ADD:  emit_add(ctx, XT_ASM_TMP, d, v); break;
                case PIR_RMW_SUB:  emit_sub(ctx, XT_ASM_TMP, d, v); break;
                case PIR_RMW_AND:  emit_and(ctx, XT_ASM_TMP, d, v); break;
                case PIR_RMW_OR:   emit_or(ctx, XT_ASM_TMP, d, v); break;
                case PIR_RMW_XOR:  emit_xor(ctx, XT_ASM_TMP, d, v); break;
                case PIR_RMW_NAND:
                    emit_and(ctx, XT_ASM_TMP, d, v);
                    emit_neg(ctx, XT_ASM_TMP, XT_ASM_TMP);
                    emit_addi(ctx, XT_ASM_TMP, XT_ASM_TMP, -1);
                    break;
                case PIR_RMW_MIN_S:
                    emit_mov(ctx, XT_ASM_TMP, d);
                    emit_bcc_imm(ctx, XT_BR_LT, d, v, 2);
                    emit_mov(ctx, XT_ASM_TMP, v);
                    break;
                case PIR_RMW_MIN_U:
                    emit_mov(ctx, XT_ASM_TMP, d);
                    emit_bcc_imm(ctx, XT_BR_LTU, d, v, 2);
                    emit_mov(ctx, XT_ASM_TMP, v);
                    break;
                case PIR_RMW_MAX_S:
                    emit_mov(ctx, XT_ASM_TMP, d);
                    emit_bcc_imm(ctx, XT_BR_GE, d, v, 2);
                    emit_mov(ctx, XT_ASM_TMP, v);
                    break;
                case PIR_RMW_MAX_U:
                    emit_mov(ctx, XT_ASM_TMP, d);
                    emit_bcc_imm(ctx, XT_BR_GEU, d, v, 2);
                    emit_mov(ctx, XT_ASM_TMP, v);
                    break;
            }
            emit_ldst(ctx, st_op, sh, XT_ASM_TMP, p, 0u);
            emit_u24(ctx, XT_INSN_MEMW);
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t ld_op = (ins->width == 1u) ? XT_MEM_L8UI
                           : (ins->width == 2u) ? XT_MEM_L16UI : XT_MEM_L32I;
            uint32_t st_op = (ins->width == 1u) ? XT_MEM_S8I
                           : (ins->width == 2u) ? XT_MEM_S16I : XT_MEM_S32I;
            uint32_t sh    = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u : 2u;
            emit_u24(ctx, XT_INSN_MEMW);
            emit_ldst(ctx, ld_op, sh, d_old, p, 0u);
            emit_movi(ctx, d_ok, 0);
            emit_bcc_imm(ctx, XT_BR_NE, d_old, exp, 5); /* skip stm(3B)+movi(3B): (pc+9)-(pc+4)=5 */
            emit_ldst(ctx, st_op, sh, des, p, 0u);
            emit_movi(ctx, d_ok, 1);
            emit_u24(ctx, XT_INSN_MEMW);
            return true;
        }

        case MI_RV32_J:
            emit_j_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_RV32_BCC: {
            MCond cc = ins->ops[0].u.cond;
            uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
            bool lhs_z = (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0);
            bool rhs_z = (ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0);

            if (lhs_z || rhs_z) {
                MPReg reg = rhs_z ? ins->ops[1].u.preg : ins->ops[2].u.preg;
                if (lhs_z && !rhs_z) {
                    /* Canonicalize (0 <cc> reg) to (reg <swapped_cc> 0). */
                    switch (cc) {
                        case MCOND_LT: cc = MCOND_GT; break;
                        case MCOND_GT: cc = MCOND_LT; break;
                        case MCOND_LE: cc = MCOND_GE; break;
                        case MCOND_GE: cc = MCOND_LE; break;
                        case MCOND_CC: cc = MCOND_HI; break;
                        case MCOND_HI: cc = MCOND_CC; break;
                        case MCOND_CS: cc = MCOND_LS; break;
                        case MCOND_LS: cc = MCOND_CS; break;
                        case MCOND_EQ: case MCOND_NE:
                        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                        case MCOND_P:  case MCOND_NP:
                            break;
                    }
                }
                if (cc == MCOND_HI) cc = MCOND_NE;
                else if (cc == MCOND_LS) cc = MCOND_EQ;
                else if (cc == MCOND_CC) return true; /* reg <u 0 is always false */
                else if (cc == MCOND_CS) {            /* reg >=u 0 is always true */
                    emit_j_blk(ctx, tb);
                    return true;
                }

                bool has_z = false;
                uint32_t dir_z = 0u, inv_z = 0u;
                switch (cc) {
                    case MCOND_EQ: dir_z = XT_BRZ_EQ; inv_z = XT_BRZ_NE; has_z = true; break;
                    case MCOND_NE: dir_z = XT_BRZ_NE; inv_z = XT_BRZ_EQ; has_z = true; break;
                    case MCOND_LT: dir_z = XT_BRZ_LT; inv_z = XT_BRZ_GE; has_z = true; break;
                    case MCOND_GE: dir_z = XT_BRZ_GE; inv_z = XT_BRZ_LT; has_z = true; break;
                    case MCOND_GT:
                    case MCOND_LE:
                    case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
                    case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                    case MCOND_P:  case MCOND_NP:
                        break;
                }
                if (has_z) {
                    if (ctx->direct_bccz) {
                        emit_bccz_blk(ctx, dir_z, reg, tb);
                    } else {
                        emit_bccz_imm(ctx, inv_z, reg, 2); /* skip 3B j: (pc+6)-(pc+4)=2 */
                        emit_j_blk(ctx, tb);
                    }
                    return true;
                }
                /* MCOND_GT (reg >s 0 => 0 <s reg) / MCOND_LE (reg <=s 0 => 0 >=s reg). */
                emit_movi(ctx, XT_ASM_TMP, 0);
                uint32_t d_op = (cc == MCOND_GT) ? XT_BR_LT : XT_BR_GE;
                uint32_t i_op = (cc == MCOND_GT) ? XT_BR_GE : XT_BR_LT;
                if (ctx->direct_bcc) {
                    emit_bcc_blk(ctx, d_op, XT_ASM_TMP, reg, tb);
                } else {
                    emit_bcc_imm(ctx, i_op, XT_ASM_TMP, reg, 2);
                    emit_j_blk(ctx, tb);
                }
                return true;
            }

            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            uint32_t dir_op = XT_BR_EQ;
            uint32_t inv_op = XT_BR_NE;
            MPReg lhs = a, rhs = b;
            switch (cc) {
                case MCOND_EQ: dir_op = XT_BR_EQ;  inv_op = XT_BR_NE;  break;
                case MCOND_NE: dir_op = XT_BR_NE;  inv_op = XT_BR_EQ;  break;
                case MCOND_LT: dir_op = XT_BR_LT;  inv_op = XT_BR_GE;  break;
                case MCOND_GE: dir_op = XT_BR_GE;  inv_op = XT_BR_LT;  break;
                case MCOND_GT: dir_op = XT_BR_LT;  inv_op = XT_BR_GE;  lhs = b; rhs = a; break;
                case MCOND_LE: dir_op = XT_BR_GE;  inv_op = XT_BR_LT;  lhs = b; rhs = a; break;
                case MCOND_CC: dir_op = XT_BR_LTU; inv_op = XT_BR_GEU; break;
                case MCOND_CS: dir_op = XT_BR_GEU; inv_op = XT_BR_LTU; break;
                case MCOND_HI: dir_op = XT_BR_LTU; inv_op = XT_BR_GEU; lhs = b; rhs = a; break;
                case MCOND_LS: dir_op = XT_BR_GEU; inv_op = XT_BR_LTU; lhs = b; rhs = a; break;
                case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                case MCOND_P:  case MCOND_NP:
                    dir_op = XT_BR_EQ; inv_op = XT_BR_NE; break;
            }
            if (ctx->direct_bcc) {
                emit_bcc_blk(ctx, dir_op, lhs, rhs, tb);
            } else {
                emit_bcc_imm(ctx, inv_op, lhs, rhs, 2); /* skip 3B j: (pc+6)-(pc+4)=2 */
                emit_j_blk(ctx, tb);
            }
            return true;
        }

        case MI_RV32_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            add_body_reloc(ctx, ctx->body.len, sym, R_XTENSA_SLOT0_OP, ins->ops[0].u.sym.offset);
            emit_u24(ctx, XT_INSN_CALL0);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit_callx0(ctx, ins->ops[0].u.preg);
            return true;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg t1  = (idx == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);

            emit_li32(ctx, XT_ASM_TMP, jt->num_entries);
            emit_bcc_imm(ctx, XT_BR_LTU, idx, XT_ASM_TMP, 2); /* skip 3B j def_b */
            emit_j_blk(ctx, def_b);
            emit_slli(ctx, t1, idx, 2u);
            emit_l32r_sym(ctx, XT_ASM_TMP, ctx->jt_syms[jtid], 0);
            emit_add(ctx, XT_ASM_TMP, XT_ASM_TMP, t1);
            emit_ldst(ctx, XT_MEM_L32I, 2u, XT_ASM_TMP, XT_ASM_TMP, 0u);
            emit_jx(ctx, XT_ASM_TMP);
            return true;
        }

        case MI_RV32_RET:
            emit_u24(ctx, XT_INSN_RET);
            return true;

        case MI_RV32_UNIMP:
            emit_u24(ctx, XT_INSN_ILL);
            return true;

        default:
            return false;
    }
}

/* =========================================================================
 * Function Layout, Fixup Resolution, and Emitter Vtable
 * ========================================================================= */

static bool xt_is_rel_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: case MCOND_NE:
        case MCOND_LT: case MCOND_GE: case MCOND_GT: case MCOND_LE:
        case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
            return true;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return false;
    }
    return false;
}

static void xt_free_buffers(XtEncCtx *ctx) {
    free(ctx->body.data);
    free(ctx->lits);
    free(ctx->lit_refs);
    free(ctx->fixups);
    free(ctx->relocs);
    ctx->body.data   = NULL;
    ctx->body.len    = 0u;
    ctx->body.cap    = 0u;
    ctx->lits        = NULL;
    ctx->lit_len     = 0u;
    ctx->lit_cap     = 0u;
    ctx->lit_refs    = NULL;
    ctx->lit_ref_len = 0u;
    ctx->lit_ref_cap = 0u;
    ctx->fixups      = NULL;
    ctx->fix_len     = 0u;
    ctx->fix_cap     = 0u;
    ctx->relocs      = NULL;
    ctx->reloc_len   = 0u;
    ctx->reloc_cap   = 0u;
}

static uint64_t xt_max_inst_bytes(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_SRLI:
            return (ins->aux_id == 1u) ? 9u : 3u;
        case MI_RV32_ADDI:
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI:
        case MI_RV32_SLL:
        case MI_RV32_SRL:
        case MI_RV32_SRA:
            return 6u;
        case MI_RV32_ST:
        case MI_RV32_BCC:
            return 9u;
        case MI_RV32_SLT:
        case MI_RV32_SLTU:
        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ:
            return 12u;
        case MI_RV32_LD:
            return 15u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            return 21u;
        case MI_RV32_SWITCH_TBL:
            return 24u;
        default:
            return 3u;
    }
}

static PirObjSymBind xt_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool xt_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    XtEncCtx *ctx = (XtEncCtx *)em->ctx;
    ctx->obj->elf_flags     = EF_XTENSA_DEFAULT;
    ctx->obj->has_elf_flags = true;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool xt_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    XtEncCtx *ctx = (XtEncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx  = mf->fn_index;
    ctx->body.len    = 0u;
    ctx->lit_len     = 0u;
    ctx->lit_ref_len = 0u;
    ctx->fix_len     = 0u;
    ctx->reloc_len   = 0u;

    /* Pre-create local symbols for any switch jump tables in this function. */
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();
    for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
        char jn[64];
        snprintf(jn, sizeof(jn), ".LF%u_JT%u", mf->fn_index, j);
        ctx->jt_syms[j] = pir_obj_find_or_add_sym(ctx->obj, jn, true);
    }

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    /* Compute conservative upper-bound byte offsets per block for direct branch selection. */
    uint64_t *blk_est = nb ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    uint64_t *blk_off = nb ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    if (nb && (!blk_est || !blk_off)) abort();

    uint64_t est_cur = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_est[b] = est_cur;
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_cur += xt_max_inst_bytes(&blk->insts.data[j]);
        }
    }
    if (blk_est) blk_est[nb] = est_cur;

    /* Pass 1: encode function body into temporary buffer while gathering literals & fixups. */
    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (blk_skip[b]) continue;
        blk_off[b] = ctx->body.len;
        const MBlock *blk = &mf->blocks.data[b];

        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;

        uint64_t ins_est = blk_est[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];

            /* Branch inversion & fallthrough elision for trailing BCC + J pair. */
            if (ins->op == MI_RV32_BCC && j + 2u == blk->insts.len &&
                blk->insts.data[j + 1u].op == MI_RV32_J) {
                const MInst *jmp = &blk->insts.data[j + 1u];
                uint32_t t_r = redir_blk(ctx, ins->ops[3].u.block_id);
                uint32_t f_r = redir_blk(ctx, jmp->ops[0].u.block_id);
                bool want_inv = (t_r == next_b) || (f_r != next_b && f_r <= b && t_r > b);
                if (want_inv && xt_is_rel_cond(ins->ops[0].u.cond)) {
                    MCond inv_cc = pir_asm_invert_cond(ins->ops[0].u.cond);
                    MInst inv_bcc = *ins;
                    inv_bcc.ops[0] = mop_cond(inv_cc);
                    inv_bcc.ops[3] = mop_block(f_r);
                    uint64_t tb_est = (f_r < nb) ? blk_est[f_r] : est_cur;
                    uint64_t dist = (tb_est >= ins_est) ? (tb_est - ins_est) : (ins_est - tb_est);
                    ctx->direct_bcc  = (dist + 12u <= 120u);
                    ctx->direct_bccz = (dist + 12u <= 2000u);
                    ok = encode_inst(ctx, mf, &inv_bcc);
                    if (ok && t_r != next_b) {
                        emit_j_blk(ctx, t_r);
                    }
                    break;
                }
            }

            if (ins->op == MI_RV32_J && j + 1u == blk->insts.len) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                    ins_est += xt_max_inst_bytes(ins);
                    continue;
                }
            }

            if (ins->op == MI_RV32_BCC) {
                uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
                uint64_t tb_est = (tb < nb) ? blk_est[tb] : est_cur;
                uint64_t dist = (tb_est >= ins_est) ? (tb_est - ins_est) : (ins_est - tb_est);
                ctx->direct_bcc  = (dist + 12u <= 120u);
                ctx->direct_bccz = (dist + 12u <= 2000u);
            }

            ok = encode_inst(ctx, mf, ins);
            ins_est += xt_max_inst_bytes(ins);
        }
    }

    /* Pass 2: validate & patch all l32r/branch fixups in ctx->body BEFORE
     * mutating ctx->obj so any out-of-range offset fails cleanly without
     * leaving partial literal pool bytes, relocations, or symbols behind. */
    if (ok) {
        uint64_t sec_pos  = cur_sec_pos(ctx);
        uint64_t lit_base = (sec_pos + 3u) & ~UINT64_C(3);
        uint64_t fn_start = lit_base + (uint64_t)ctx->lit_len * 4u;

        /* Validate & patch all backward l32r instructions in body. */
        for (uint32_t i = 0u; i < ctx->lit_ref_len && ok; ++i) {
            const XtLitRef *ref = &ctx->lit_refs[i];
            uint64_t lit_off = lit_base + (uint64_t)ref->lit_id * 4u;
            uint64_t pc      = fn_start + ref->body_pos;
            uint64_t base    = (pc + 3u) & ~UINT64_C(3);
            int64_t  diff    = (int64_t)lit_off - (int64_t)base;
            if ((diff & 3) != 0 || diff >= 0 || diff < -262144) {
                fprintf(stderr, "xtensa_encode: l32r offset out of range (%" PRId64 ") in %s\n",
                        diff, fn->name ? fn->name : "<anon>");
                ok = false;
                break;
            }
            uint32_t imm16 = ((uint32_t)(int32_t)diff >> 2u) & 0xFFFFu;
            uint32_t w = (imm16 << 8u) | (ref->rt << 4u) | 1u;
            buf_patch_u24(&ctx->body, ref->body_pos, w);
        }

        /* Validate & patch all intra-function branch fixups (j, b<cc>, b<cc>z). */
        for (uint32_t i = 0u; i < ctx->fix_len && ok; ++i) {
            const XtFixup *fx = &ctx->fixups[i];
            if (fx->target_b >= nb) {
                ok = false;
                break;
            }
            int64_t diff = (int64_t)blk_off[fx->target_b] - (int64_t)(fx->body_pos + 4u);
            uint32_t w = buf_read_u24(&ctx->body, fx->body_pos);
            if (fx->kind == XT_FIX_J) {
                if (diff < -131072 || diff > 131071) {
                    fprintf(stderr, "xtensa_encode: j displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x3Fu) | (((uint32_t)(int32_t)diff & 0x3FFFFu) << 6u);
            } else if (fx->kind == XT_FIX_BCC) {
                if (diff < -128 || diff > 127) {
                    fprintf(stderr, "xtensa_encode: b<cc> displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x00FFFFu) | (((uint32_t)(int32_t)diff & 0xFFu) << 16u);
            } else { /* XT_FIX_BCCZ */
                if (diff < -2048 || diff > 2047) {
                    fprintf(stderr, "xtensa_encode: b<cc>z displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x000FFFu) | (((uint32_t)(int32_t)diff & 0xFFFu) << 12u);
            }
            buf_patch_u24(&ctx->body, fx->body_pos, w);
        }

        if (ok) {
            /* Emit backward literal pool immediately before 4-byte-aligned function entry. */
            pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
            for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
                const XtLitEntry *le = &ctx->lits[i];
                if (le->kind == XT_LIT_CONST) {
                    pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, le->val);
                } else {
                    uint64_t slot_off = cur_sec_pos(ctx);
                    pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, 0u);
                    pir_obj_add_reloc(ctx->obj, ctx->cur_sec, slot_off,
                                      le->sym_idx, PIR_REL_ABS32, le->addend);
                }
            }

            /* Function entry is already 4-byte aligned (lit_base % 4 == 0, each literal is 4B). */
            uint32_t fn_sym = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                 fn_start, ctx->body.len, xt_bind(fn->linkage),
                                                 PIR_SYM_FUNC);

            /* Stream finalized machine code bytes and body relocations into section. */
            if (ctx->body.len > 0u) {
                pir_obj_emit_bytes(ctx->obj, ctx->cur_sec, ctx->body.data, ctx->body.len);
            }
            for (uint32_t i = 0u; i < ctx->reloc_len; ++i) {
                const XtBodyReloc *rl = &ctx->relocs[i];
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fn_start + rl->body_pos,
                                      rl->sym_idx, rl->elf_r_type, rl->addend);
            }
            pir_obj_set_sym_size(ctx->obj, fn_sym, ctx->body.len);

            /* Emit 4-byte-aligned switch jump tables in .rodata referencing local .Lfn<idx>. */
            if (ctx->jt_count > 0u) {
                char fn_lbl[64];
                snprintf(fn_lbl, sizeof(fn_lbl), ".Lfn%u", mf->fn_index);
                uint32_t fn_local_sym = pir_obj_define_sym(ctx->obj, fn_lbl, true, ctx->cur_sec,
                                                           fn_start, 0u,
                                                           PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
                for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
                    const MJTable *jt = &mf->jtables.data[j];
                    pir_obj_sec_align(ctx->obj, ro_sec, 4u);
                    uint64_t jt_off = ctx->obj->secs[ro_sec].len;
                    char jn[64];
                    snprintf(jn, sizeof(jn), ".LF%u_JT%u", mf->fn_index, j);
                    pir_obj_define_sym(ctx->obj, jn, true, ro_sec, jt_off,
                                       (uint64_t)jt->num_entries * 4u,
                                       PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        uint64_t entry_off = ctx->obj->secs[ro_sec].len;
                        pir_obj_emit_u32_le(ctx->obj, ro_sec, 0u);
                        pir_obj_add_reloc(ctx->obj, ro_sec, entry_off,
                                          fn_local_sym, PIR_REL_ABS32, (int64_t)blk_off[tb]);
                    }
                }
            }
        }
    }

    free(blk_est);
    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);

    if (!ok) {
        xt_free_buffers(ctx);
    }
    return ok;
}

static bool xt_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    XtEncCtx *ctx = (XtEncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool xt_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    XtEncCtx *ctx = (XtEncCtx *)em->ctx;
    xt_free_buffers(ctx);
    return true;
}

void pir_xtensa_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_xtensa_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    XtEncCtx *ctx = (XtEncCtx *)calloc(1u, sizeof(XtEncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = xt_obj_emit_header;
    em->emit_function      = xt_obj_emit_function;
    em->emit_globals       = xt_obj_emit_globals;
    em->emit_module_footer = xt_obj_emit_footer;
}

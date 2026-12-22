/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard PPC64 ELFv2 ELF64 RELA relocations */
#define R_PPC64_REL24      10u
#define R_PPC64_TOC16_LO   48u
#define R_PPC64_TOC16_HA   50u
#define R_PPC64_TPREL16_LO 70u
#define R_PPC64_TPREL16_HA 72u
#define R_PPC64_REL16_LO   250u
#define R_PPC64_REL16_HA   252u

/* ELFv2 STO_PPC64_LOCAL_BIT for 2-instruction (+8 byte) local entry point */
#define STO_PPC64_LOCAL_8  0x60u

typedef enum {
    PPC64_FIX_B24 = 0,
    PPC64_FIX_BC14,
    PPC64_FIX_JT_ENTRY,
} Ppc64FixKind;

typedef struct {
    Ppc64FixKind kind;
    uint64_t     pos;
    uint32_t     target_b;
    uint64_t     jt_base;
} Ppc64Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    Ppc64Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
    PirConstPool         cpool;
    uint32_t            *cpool_syms;
    uint32_t             cpool_syms_cap;
} Ppc64EncCtx;

static uint32_t gp_num(MPReg p) { return ppc_reg_num(p) & 31u; }
static uint32_t fp_num(MPReg p) { return ppc_reg_num(p) & 31u; }
static uint32_t redir_blk(const Ppc64EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const Ppc64EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(Ppc64EncCtx *ctx, uint32_t w) { pir_obj_emit_u32(ctx->obj, ctx->cur_sec, w); }

static void patch32(Ppc64EncCtx *ctx, uint64_t pos, uint32_t w) {
    if (ctx->target->is_big_endian) pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, pos, w);
    else                            pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, pos, w);
}

static uint32_t read32(const Ppc64EncCtx *ctx, uint64_t pos) {
    const uint8_t *p = ctx->obj->secs[ctx->cur_sec].data + pos;
    if (ctx->target->is_big_endian) {
        return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) | ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
    }
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static void add_fixup(Ppc64EncCtx *ctx, Ppc64FixKind k, uint64_t pos, uint32_t target_b, uint64_t jt_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Ppc64Fixup *nf = (Ppc64Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Ppc64Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Ppc64Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_base  = jt_base;
}

/* ---- PowerPC instruction form builders ---- */

static uint32_t ppc_d(uint32_t op, uint32_t rt, uint32_t ra, int32_t imm16) {
    return (op << 26u) | ((rt & 31u) << 21u) | ((ra & 31u) << 16u) | ((uint32_t)imm16 & 0xFFFFu);
}
static uint32_t ppc_ds(uint32_t op, uint32_t rt, uint32_t ra, int32_t disp, uint32_t xo) {
    return (op << 26u) | ((rt & 31u) << 21u) | ((ra & 31u) << 16u) | ((uint32_t)disp & 0xFFFCu) | (xo & 3u);
}
static uint32_t ppc_x(uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t xo, uint32_t rc) {
    return (op << 26u) | ((a & 31u) << 21u) | ((b & 31u) << 16u) | ((c & 31u) << 11u) | ((xo & 0x3FFu) << 1u) | (rc & 1u);
}
static uint32_t ppc_a(uint32_t op, uint32_t rt, uint32_t ra, uint32_t rb, uint32_t rc_op, uint32_t xo) {
    return (op << 26u) | ((rt & 31u) << 21u) | ((ra & 31u) << 16u) | ((rb & 31u) << 11u) | ((rc_op & 31u) << 6u) | ((xo & 31u) << 1u);
}
static uint32_t ppc_m(uint32_t op, uint32_t rs, uint32_t ra, uint32_t sh, uint32_t mb, uint32_t me) {
    return (op << 26u) | ((rs & 31u) << 21u) | ((ra & 31u) << 16u) | ((sh & 31u) << 11u) | ((mb & 31u) << 6u) | ((me & 31u) << 1u);
}
static uint32_t ppc_md(uint32_t rs, uint32_t ra, uint32_t sh, uint32_t m_bit, uint32_t xo) {
    /* rldicl (xo=0) / rldicr (xo=1): sh6 split into sh[4:0]@11 and sh[5]@1; mb6/me6 split [4:0]@6 and [5]@5 */
    uint32_t sh_lo = sh & 31u, sh_hi = (sh >> 5u) & 1u;
    uint32_t m_enc = ((m_bit & 31u) << 1u) | ((m_bit >> 5u) & 1u);
    return (30u << 26u) | ((rs & 31u) << 21u) | ((ra & 31u) << 16u) | (sh_lo << 11u)
         | (m_enc << 5u) | ((xo & 7u) << 2u) | (sh_hi << 1u);
}
static uint32_t ppc_i(int32_t delta, bool lk) {
    return (18u << 26u) | ((uint32_t)delta & 0x03FFFFFCu) | (lk ? 1u : 0u);
}
static uint32_t ppc_b(uint32_t bo, uint32_t bi, int32_t delta) {
    return (16u << 26u) | ((bo & 31u) << 21u) | ((bi & 31u) << 16u) | ((uint32_t)delta & 0xFFFCu);
}
static uint32_t ppc_vx(uint32_t vt, uint32_t va, uint32_t vb, uint32_t xo) {
    return (4u << 26u) | ((vt & 31u) << 21u) | ((va & 31u) << 16u) | ((vb & 31u) << 11u) | (xo & 0x7FFu);
}
static uint32_t ppc_va(uint32_t vt, uint32_t va, uint32_t vb, uint32_t vc, uint32_t xo) {
    return (4u << 26u) | ((vt & 31u) << 21u) | ((va & 31u) << 16u) | ((vb & 31u) << 11u) | ((vc & 31u) << 6u) | (xo & 0x3Fu);
}
static uint32_t ppc_xx1(uint32_t xs, uint32_t ra, uint32_t rb, uint32_t xo) {
    return (31u << 26u) | ((xs & 31u) << 21u) | ((ra & 31u) << 16u) | ((rb & 31u) << 11u)
         | ((xo & 0x3FFu) << 1u) | ((xs >> 5u) & 1u);
}
static uint32_t ppc_xx2(uint32_t xt, uint32_t xb, uint32_t xo) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xb & 31u) << 11u) | ((xo & 0x1FFu) << 2u)
         | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}
static uint32_t ppc_xx3(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t xo) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xa & 31u) << 16u) | ((xb & 31u) << 11u)
         | ((xo & 0xFFu) << 3u) | (((xa >> 5u) & 1u) << 2u) | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}
static uint32_t ppc_xx4(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t xc) {
    return (60u << 26u) | ((xt & 31u) << 21u) | ((xa & 31u) << 16u) | ((xb & 31u) << 11u) | ((xc & 31u) << 6u)
         | (3u << 4u) | (((xc >> 5u) & 1u) << 3u) | (((xa >> 5u) & 1u) << 2u) | (((xb >> 5u) & 1u) << 1u) | ((xt >> 5u) & 1u);
}
static uint32_t ppc_xxpermdi(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t dm) {
    return ppc_xx3(xt, xa, xb, 10u | ((dm & 3u) << 5u));
}
static uint32_t ppc_xxsldwi(uint32_t xt, uint32_t xa, uint32_t xb, uint32_t shw) {
    return ppc_xx3(xt, xa, xb, 2u | ((shw & 3u) << 5u));
}

static void enc_li64(Ppc64EncCtx *ctx, uint32_t rd, int64_t v) {
    if (v >= -32768 && v <= 32767) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)v)); /* li rd, v */
        return;
    }
    if (v >= INT32_MIN && v <= INT32_MAX) {
        uint32_t u = (uint32_t)(int32_t)v;
        int16_t hi = (int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        emit32(ctx, ppc_d(15u, rd, 0u, (int32_t)hi)); /* lis rd, hi */
        if (lo != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)lo)); /* ori rd, rd, lo */
        return;
    }
    uint64_t u = (uint64_t)v;
    int16_t  w3 = (int16_t)((u >> 48u) & 0xFFFFu);
    uint32_t w2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t w1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t w0 = (uint32_t)(u & 0xFFFFu);
    if (w3 == 0 && w2 == 0) {
        emit32(ctx, ppc_d(14u, rd, 0u, 0)); /* li rd, 0 */
        if (w1 != 0u) emit32(ctx, ppc_d(25u, rd, rd, (int32_t)w1)); /* oris */
        if (w0 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w0)); /* ori */
        return;
    }
    if (w3 == 0 && w2 < 32768u) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)w2));
    } else if (w3 == -1 && w2 >= 32768u) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)(int16_t)w2));
    } else {
        emit32(ctx, ppc_d(15u, rd, 0u, (int32_t)w3));
        if (w2 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w2));
    }
    emit32(ctx, ppc_md(rd, rd, 32u, 31u, 1u)); /* sldi rd, rd, 32 */
    if (w1 != 0u) emit32(ctx, ppc_d(25u, rd, rd, (int32_t)w1)); /* oris */
    if (w0 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w0)); /* ori */
}

static void ppc_cond_bobi(MCond c, uint32_t *bo, uint32_t *bi, uint32_t *inv_bo) {
    /* CR0 bits: 0=LT, 1=GT, 2=EQ, 3=SO/UN. BO=12 (branch if true), BO=4 (branch if false) */
    switch (c) {
        case MCOND_EQ: *bo = 12u; *inv_bo = 4u;  *bi = 2u; break;
        case MCOND_NE: *bo = 4u;  *inv_bo = 12u; *bi = 2u; break;
        case MCOND_LT: case MCOND_CC: case MCOND_MI: *bo = 12u; *inv_bo = 4u;  *bi = 0u; break;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: *bo = 4u;  *inv_bo = 12u; *bi = 0u; break;
        case MCOND_GT: case MCOND_HI: *bo = 12u; *inv_bo = 4u;  *bi = 1u; break;
        case MCOND_LE: case MCOND_LS: *bo = 4u;  *inv_bo = 12u; *bi = 1u; break;
        case MCOND_VS: case MCOND_P:  *bo = 12u; *inv_bo = 4u;  *bi = 3u; break;
        case MCOND_VC: case MCOND_NP: *bo = 4u;  *inv_bo = 12u; *bi = 3u; break;
    }
}

static void enc_bc_block(Ppc64EncCtx *ctx, MCond c, uint32_t dst_blk) {
    uint32_t bo = 12u, inv_bo = 4u, bi = 2u;
    ppc_cond_bobi(c, &bo, &bi, &inv_bo);
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(bo, bi, 0));
        add_fixup(ctx, PPC64_FIX_BC14, pos, dst_blk, 0u);
    } else {
        emit32(ctx, ppc_b(inv_bo, bi, 8));
        uint64_t bpos = cur_pos(ctx);
        emit32(ctx, ppc_i(0, false));
        add_fixup(ctx, PPC64_FIX_B24, bpos, dst_blk, 0u);
    }
}

static uint64_t reloc16_off(const Ppc64EncCtx *ctx) {
    return ctx->target->is_big_endian ? 2u : 0u;
}

static void enc_toc_addr(Ppc64EncCtx *ctx, uint32_t rd, uint32_t sym) {
    uint64_t roff = reloc16_off(ctx);
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, rd, 2u, 0)); /* addis rd, 2, sym@toc@ha */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + roff, sym, R_PPC64_TOC16_HA, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, rd, rd, 0)); /* addi rd, rd, sym@toc@l */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + roff, sym, R_PPC64_TOC16_LO, 0);
}

static uint32_t enc_const_pool_sym(Ppc64EncCtx *ctx, uint64_t bits, uint8_t width) {
    if (width == 4u) bits = (uint32_t)bits;
    uint32_t prev_len = ctx->cpool.len;
    uint32_t cid = pir_const_pool_add(&ctx->cpool, bits, width);
    if (cid < prev_len) {
        return ctx->cpool_syms[cid];
    }
    if (ctx->cpool.len > ctx->cpool_syms_cap) {
        uint32_t nc = ctx->cpool_syms_cap ? ctx->cpool_syms_cap * 2u : 16u;
        while (nc < ctx->cpool.len) nc *= 2u;
        uint32_t *ns = (uint32_t *)realloc(ctx->cpool_syms, (size_t)nc * sizeof(uint32_t));
        if (!ns) abort();
        ctx->cpool_syms     = ns;
        ctx->cpool_syms_cap = nc;
    }
    uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
    pir_obj_sec_align(ctx->obj, ro, width == 4u ? 4u : 8u);
    uint64_t co = ctx->obj->secs[ro].len;
    char cn[64];
    snprintf(cn, sizeof(cn), ".LFC_%u", cid);
    uint32_t csym = pir_obj_define_sym(ctx->obj, cn, true, ro, co, width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    if (width == 4u) pir_obj_emit_u32(ctx->obj, ro, (uint32_t)bits);
    else             pir_obj_emit_u64(ctx->obj, ro, bits);
    ctx->cpool_syms[cid] = csym;
    return csym;
}

static bool encode_inst(Ppc64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_PPC_LI:
            enc_li64(ctx, gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_PPC_MR: {
            uint32_t d = gp_num(ins->ops[0].u.preg), s = gp_num(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, ppc_x(31u, s, d, s, 444u, 0u)); /* or d, s, s */
            return true;
        }

        case MI_PPC_MOV_SP: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, ppc_x(31u, 1u, r, 1u, 444u, 0u));
            else                   emit32(ctx, ppc_x(31u, r, 1u, r, 444u, 0u));
            return true;
        }

        case MI_PPC_MFLR: emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 339u, 0u)); return true;
        case MI_PPC_MTLR: emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 467u, 0u)); return true;
        case MI_PPC_STWU: emit32(ctx, ppc_ds(62u, 1u, 1u, (int32_t)ins->ops[0].u.imm, 1u)); return true; /* stdu 1, d(1) */

        case MI_PPC_SYM_ADDR: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            enc_toc_addr(ctx, gp_num(ins->ops[0].u.preg), sym);
            return true;
        }

        case MI_PPC_TLS_ADDR: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (target->os == PIR_OS_BAREMETAL) {
                enc_toc_addr(ctx, rd, sym);
            } else {
                uint64_t roff = reloc16_off(ctx);
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, ppc_d(15u, rd, 13u, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + roff, sym, R_PPC64_TPREL16_HA, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, ppc_d(14u, rd, rd, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + roff, sym, R_PPC64_TPREL16_LO, 0);
            }
            return true;
        }

        case MI_PPC_LD: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                if (ins->width == 1u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 87u, 0u)); /* lbzx */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u)); /* extsb */
                } else if (ins->width == 2u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, ins->is_signed ? 343u : 279u, 0u)); /* lhax / lhzx */
                } else if (ins->width == 4u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, ins->is_signed ? 341u : 23u, 0u)); /* lwax / lwzx */
                } else {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 21u, 0u)); /* ldx */
                }
                return true;
            }
            int32_t  d  = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                emit32(ctx, ppc_d(34u, rd, ra, d)); /* lbz */
                if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u)); /* extsb */
            } else if (ins->width == 2u) {
                emit32(ctx, ppc_d(ins->is_signed ? 42u : 40u, rd, ra, d)); /* lha / lhz */
            } else if (ins->width == 4u) {
                if (ins->is_signed && (d & 3) == 0) {
                    emit32(ctx, ppc_ds(58u, rd, ra, d, 2u)); /* lwa */
                } else {
                    emit32(ctx, ppc_d(32u, rd, ra, d)); /* lwz */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 986u, 0u)); /* extsw */
                }
            } else {
                emit32(ctx, ppc_ds(58u, rd, ra, d, 0u)); /* ld */
            }
            return true;
        }

        case MI_PPC_ST: {
            uint32_t rs = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                uint32_t xo = (ins->width == 1u) ? 215u /* stbx */
                            : (ins->width == 2u) ? 407u /* sthx */
                            : (ins->width == 4u) ? 151u /* stwx */
                                                 : 149u /* stdx */;
                emit32(ctx, ppc_x(31u, rs, ra, rb, xo, 0u));
                return true;
            }
            int32_t  d  = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u)      emit32(ctx, ppc_d(38u, rs, ra, d)); /* stb */
            else if (ins->width == 2u) emit32(ctx, ppc_d(44u, rs, ra, d)); /* sth */
            else if (ins->width == 4u) emit32(ctx, ppc_d(36u, rs, ra, d)); /* stw */
            else                       emit32(ctx, ppc_ds(62u, rs, ra, d, 0u)); /* std */
            return true;
        }

        case MI_PPC_FLD:
            if (ins->ops[2].kind == MOP_PREG) {
                emit32(ctx, ppc_x(31u, fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                                  gp_num(ins->ops[2].u.preg), ins->width == 4u ? 535u : 599u, 0u));
                return true;
            }
            emit32(ctx, ppc_d(ins->width == 4u ? 48u : 50u, fp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_FST:
            if (ins->ops[2].kind == MOP_PREG) {
                emit32(ctx, ppc_x(31u, fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                                  gp_num(ins->ops[2].u.preg), ins->width == 4u ? 663u : 727u, 0u));
                return true;
            }
            emit32(ctx, ppc_d(ins->width == 4u ? 52u : 54u, fp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_SUB:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg), 40u, 0u));
            return true;
        case MI_PPC_NEG:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, 104u, 0u));
            return true;
        case MI_PPC_MULLI:
            emit32(ctx, ppc_d(7u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_ADD:    emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), 266u, 0u)); return true;
        case MI_PPC_MULLW:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 233u : 235u, 0u)); return true;
        case MI_PPC_MULHW:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 73u : 75u, 0u)); return true;
        case MI_PPC_MULHWU: emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 9u : 11u, 0u)); return true;
        case MI_PPC_DIVW:   emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 489u : 491u, 0u)); return true;
        case MI_PPC_DIVWU:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 457u : 459u, 0u)); return true;

        /* Logical & shift X-form: (RS@21, RA@16, RB@11) */
        case MI_PPC_AND:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), ins->aux_id == 1u ? 60u : 28u, 0u)); return true;
        case MI_PPC_OR:   emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 444u, 0u)); return true;
        case MI_PPC_XOR:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 316u, 0u)); return true;
        case MI_PPC_NOR:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 124u, 0u)); return true;
        case MI_PPC_SLW: {
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg), rb = gp_num(ins->ops[2].u.preg);
            if (ins->aux_id == 1u) {
                if (ins->width == 8u) {
                    /* rldcl ra, rs, rb, 0 (MDS-form: op=30, RS@21, RA@16, RB@11, mb=0@5, xo=8@1) */
                    emit32(ctx, (30u << 26u) | (rs << 21u) | (ra << 16u) | (rb << 11u) | (8u << 1u));
                } else {
                    /* rlwnm ra, rs, rb, 0, 31 (M-form: op=23) */
                    emit32(ctx, ppc_m(23u, rs, ra, rb, 0u, 31u));
                }
            } else {
                emit32(ctx, ppc_x(31u, rs, ra, rb, ins->width == 8u ? 27u : 24u, 0u));
            }
            return true;
        }
        case MI_PPC_SRW:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 539u : 536u, 0u)); return true;
        case MI_PPC_SRAW: emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 794u : 792u, 0u)); return true;

        case MI_PPC_ADDI: emit32(ctx, ppc_d(14u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_ANDI: emit32(ctx, ppc_d(28u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_ORI:  emit32(ctx, ppc_d(24u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_XORI: emit32(ctx, ppc_d(26u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;

        case MI_PPC_SLWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->width == 8u) emit32(ctx, ppc_md(rs, ra, sh & 63u, 63u - (sh & 63u), 1u));
            else                  emit32(ctx, ppc_m(21u, rs, ra, sh & 31u, 0u, 31u - (sh & 31u)));
            return true;
        }
        case MI_PPC_SRWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->aux_id == 1u) {
                if (ins->width == 8u) emit32(ctx, ppc_md(rs, ra, sh & 63u, 0u, 0u)); /* rldicl ra, rs, sh, 0 */
                else                  emit32(ctx, ppc_m(21u, rs, ra, sh & 31u, 0u, 31u)); /* rlwinm ra, rs, sh, 0, 31 */
            } else if (ins->width == 8u) {
                emit32(ctx, ppc_md(rs, ra, (64u - (sh & 63u)) & 63u, sh & 63u, 0u));
            } else {
                emit32(ctx, ppc_m(21u, rs, ra, (32u - (sh & 31u)) & 31u, sh & 31u, 31u));
            }
            return true;
        }
        case MI_PPC_SRAWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->width == 8u) {
                uint32_t s5 = sh & 31u, s1 = (sh >> 5u) & 1u;
                emit32(ctx, (31u << 26u) | (rs << 21u) | (ra << 16u) | (s5 << 11u) | (413u << 2u) | (s1 << 1u));
            } else {
                emit32(ctx, ppc_x(31u, rs, ra, sh & 31u, 824u, 0u));
            }
            return true;
        }

        case MI_PPC_EXTSB: {
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->aux_id == 1u) emit32(ctx, ppc_md(rs, ra, 0u, 32u, 0u)); /* clrldi ra, rs, 32 */
            else                   emit32(ctx, ppc_x(31u, rs, ra, 0u, 954u, 0u)); /* extsb ra, rs */
            return true;
        }
        case MI_PPC_EXTSH:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u,
                              ins->width == 8u ? 986u : 922u, 0u));
            return true;

        case MI_PPC_CMPW:   emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, 0u)); return true;
        case MI_PPC_CMPWI:  emit32(ctx, ppc_d(11u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm)); return true;
        case MI_PPC_CMPLW:  emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 32u, 0u)); return true;
        case MI_PPC_CMPLWI: emit32(ctx, ppc_d(10u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm)); return true;

        case MI_PPC_CROR:
            emit32(ctx, ppc_x(19u, (ins->aux_id >> 16u) & 31u, (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u, 449u, 0u));
            return true;

        case MI_PPC_ISEL:
            emit32(ctx, ppc_a(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[2].u.preg), ins->aux_id & 31u, 15u));
            return true;

        case MI_PPC_SETCC: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            MCond c = ins->ops[1].u.cond;
            uint32_t rot = 3u;
            bool inv = false;
            switch (c) {
                case MCOND_LT: case MCOND_CC: case MCOND_MI: rot = 1u; inv = false; break;
                case MCOND_GE: case MCOND_CS: case MCOND_PL: rot = 1u; inv = true;  break;
                case MCOND_GT: case MCOND_HI: rot = 2u; inv = false; break;
                case MCOND_LE: case MCOND_LS: rot = 2u; inv = true;  break;
                case MCOND_EQ:                rot = 3u; inv = false; break;
                case MCOND_NE:                rot = 3u; inv = true;  break;
                case MCOND_VS: case MCOND_P:  rot = 4u; inv = false; break;
                case MCOND_VC: case MCOND_NP: rot = 4u; inv = true;  break;
            }
            emit32(ctx, ppc_x(31u, rd, 0u, 0u, 19u, 0u));      /* mfcr rd */
            emit32(ctx, ppc_m(21u, rd, rd, rot, 31u, 31u));    /* rlwinm rd, rd, rot, 31, 31 */
            if (inv) emit32(ctx, ppc_d(26u, rd, rd, 1));       /* xori rd, rd, 1 */
            return true;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED: break;
                case PIR_ORDER_ACQUIRE: emit32(ctx, 0x7C2004ACu); break; /* lwsync */
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST: emit32(ctx, 0x7C0004ACu); break; /* sync */
            }
            return true;

        case MI_PPC_ATOMIC_RMW: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t ptr = gp_num(ins->ops[1].u.preg);
            uint32_t val = gp_num(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit32(ctx, 0x7C0004ACu); /* sync */
            if (ins->width == 8u || ins->width == 4u) {
                uint32_t ldx = (ins->width == 8u) ? 84u : 20u;
                uint32_t stx = (ins->width == 8u) ? 214u : 150u;
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, ptr, ldx, 0u));
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, ppc_x(31u, 0u, rd, val, 266u, 0u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, ppc_x(31u, 0u, val, rd, 40u, 0u));  break;
                    case PIR_RMW_AND:  emit32(ctx, ppc_x(31u, rd, 0u, val, 28u, 0u));  break;
                    case PIR_RMW_OR:   emit32(ctx, ppc_x(31u, rd, 0u, val, 444u, 0u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, ppc_x(31u, rd, 0u, val, 316u, 0u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, ppc_x(31u, val, 0u, val, 444u, 0u)); break;
                    default: break;
                }
                emit32(ctx, ppc_x(31u, 0u, 0u, ptr, stx, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx)))); /* bne lp */
                emit32(ctx, 0x4C00012Cu); /* isync */
            } else {
                uint32_t wmask = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_x(31u, ptr, 0u, ptr, 444u, 0u));
                emit32(ctx, ppc_md(0u, 11u, 0u, 61u, 1u)); /* clrrdi 11, 0, 2 */
                emit32(ctx, ppc_d(28u, 0u, 12u, (int32_t)offmask));
                if (target->is_big_endian) {
                    emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask)); /* xori 12, 12, offmask */
                }
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u)); /* slwi 12, 12, 3 */
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, 11u, 20u, 0u)); /* lwarx rd, 0, 11 */
                emit32(ctx, ppc_x(31u, rd, 0u, 12u, 536u, 0u)); /* srw 0, rd, 12 */
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 266u, 0u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, ppc_x(31u, 0u, val, 0u, 40u, 0u));  break;
                    case PIR_RMW_AND:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 28u, 0u));  break;
                    case PIR_RMW_OR:   emit32(ctx, ppc_x(31u, 0u, 0u, val, 444u, 0u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 316u, 0u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, ppc_x(31u, val, 0u, val, 444u, 0u)); break;
                    default: break;
                }
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x4C00012Cu);
                emit32(ctx, ppc_x(31u, rd, rd, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, rd, rd, (int32_t)wmask));
            }
            return true;
        }

        case MI_PPC_ATOMIC_CAS: {
            uint32_t r_old = gp_num(ins->ops[0].u.preg);
            uint32_t r_ok  = gp_num(ins->ops[1].u.preg);
            uint32_t ptr   = gp_num(ins->ops[2].u.preg);
            uint32_t exp   = gp_num(ins->ops[3].u.preg);
            uint32_t des   = gp_num(ins->ops[4].u.preg);
            emit32(ctx, 0x7C0004ACu); /* sync */
            if (ins->width == 8u || ins->width == 4u) {
                uint32_t ldx = (ins->width == 8u) ? 84u : 20u;
                uint32_t stx = (ins->width == 8u) ? 214u : 150u;
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, ptr, ldx, 0u));
                emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, r_old, exp, 0u, 0u));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, ppc_b(4u, 2u, 0));
                emit32(ctx, ppc_x(31u, des, 0u, ptr, stx, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x4C00012Cu);
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                emit32(ctx, ppc_i(8, false));
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, ppc_b(4u, 2u, (int32_t)((int64_t)fail_p - (int64_t)bne_p)));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_x(31u, ptr, 0u, ptr, 444u, 0u));
                emit32(ctx, ppc_md(0u, 11u, 0u, 61u, 1u));
                emit32(ctx, ppc_d(28u, 0u, 12u, (int32_t)offmask));
                if (target->is_big_endian) {
                    emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask)); /* xori 12, 12, offmask */
                }
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u));
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, 11u, 20u, 0u));
                emit32(ctx, ppc_x(31u, r_old, 0u, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_d(28u, exp, r_ok, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_ok, 0u, 0u));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, ppc_b(4u, 2u, 0));
                emit32(ctx, ppc_x(31u, 0u, 0u, des, 316u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_old, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x4C00012Cu);
                emit32(ctx, ppc_x(31u, r_old, r_old, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, r_old, r_old, (int32_t)wmask));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                emit32(ctx, ppc_i(12, false));
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, ppc_b(4u, 2u, (int32_t)((int64_t)fail_p - (int64_t)bne_p)));
                emit32(ctx, ppc_x(31u, 0u, r_old, 0u, 444u, 0u));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
            }
            return true;
        }

        case MI_PPC_FMR: {
            uint32_t d = fp_num(ins->ops[0].u.preg), s = fp_num(ins->ops[1].u.preg);
            if (d != s) {
                if (ins->width == 16u) emit32(ctx, ppc_vx(d, s, s, 1156u));
                else                   emit32(ctx, ppc_x(63u, d, 0u, s, 72u, 0u));
            }
            return true;
        }

        case MI_PPC_LOAD_IMM_FP: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t csym = enc_const_pool_sym(ctx, bits, ins->width == 4u ? 4u : 8u);
            uint64_t roff = reloc16_off(ctx);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 2u, 0));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + roff, csym, R_PPC64_TOC16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d(ins->width == 4u ? 48u : 50u, fd, 12u, 0));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + roff, csym, R_PPC64_TOC16_LO, 0);
            return true;
        }

        case MI_PPC_FADD: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 21u)); return true;
        case MI_PPC_FSUB: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 20u)); return true;
        case MI_PPC_FMUL: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), 0u, fp_num(ins->ops[2].u.preg), 25u)); return true;
        case MI_PPC_FDIV: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 18u)); return true;
        case MI_T2_FMADD: {
            uint32_t op  = (ins->width == 4u) ? 59u : 63u;
            uint32_t frt = fp_num(ins->ops[0].u.preg);
            uint32_t fra = fp_num(ins->ops[1].u.preg);
            uint32_t frc = fp_num(ins->ops[2].u.preg);
            uint32_t frb = fp_num(ins->ops[3].u.preg);
            uint32_t xo  = (ins->aux_id == 1u) ? 28u
                         : (ins->aux_id == 2u) ? 31u
                         : (ins->aux_id == 3u) ? 30u : 29u;
            emit32(ctx, ppc_a(op, frt, fra, frb, frc, xo));
            return true;
        }
        case MI_T2_BITOP: {
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            uint32_t xo = (ins->aux_id == 4u)
                        ? (ins->width == 8u ? 506u : 378u)  /* popcntd / popcntw */
                        : (ins->width == 8u ? 58u  : 26u);  /* cntlzd  / cntlzw  */
            emit32(ctx, ppc_x(31u, rs, ra, 0u, xo, 0u));
            return true;
        }
        case MI_PPC_FNEG:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 40u, 0u)); return true;
        case MI_PPC_FABS:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 264u, 0u)); return true;
        case MI_PPC_FSQRT: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 0u, 22u)); return true;
        case MI_PPC_FRSP:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 12u, 0u)); return true;
        case MI_PPC_FCMPU: emit32(ctx, ppc_x(63u, 0u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), 0u, 0u)); return true;

        case MI_PPC_FCTIWZ: {
            uint32_t d = fp_num(ins->ops[0].u.preg), s = fp_num(ins->ops[1].u.preg);
            switch (ins->aux_id) {
                case 0u: emit32(ctx, ppc_x(63u, d, 0u, s, 846u, 0u)); break; /* fcfid */
                case 1u: emit32(ctx, ppc_x(59u, d, 0u, s, 846u, 0u)); break; /* fcfids */
                case 2u: emit32(ctx, ppc_x(63u, d, 0u, s, 974u, 0u)); break; /* fcfidu */
                case 3u: emit32(ctx, ppc_x(59u, d, 0u, s, 974u, 0u)); break; /* fcfidus */
                case 4u: emit32(ctx, ppc_x(63u, d, 0u, s, 815u, 0u)); break; /* fctidz */
                case 5u: emit32(ctx, ppc_x(63u, d, 0u, s, 943u, 0u)); break; /* fctiduz */
                case 6u: emit32(ctx, ppc_x(31u, fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, 179u, 0u)); break; /* mtfprd */
                case 7u: emit32(ctx, ppc_x(31u, fp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u, 51u, 0u));  break; /* mffprd */
                default: emit32(ctx, ppc_x(63u, d, 0u, s, 15u, 0u));  break; /* fctiwz */
            }
            return true;
        }

        case MI_PPC_B: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, ppc_i(0, false));
            add_fixup(ctx, PPC64_FIX_B24, pos, redir_blk(ctx, ins->ops[0].u.block_id), 0u);
            return true;
        }

        case MI_PPC_BC:
            enc_bc_block(ctx, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_PPC_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, ppc_i(0, true)); /* bl 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_PPC64_REL24, 0);
            emit32(ctx, 0x60000000u); /* nop (TOC restore slot) */
            return true;
        }

        case MI_PPC_CALL_IND: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            emit32(ctx, ppc_ds(62u, 2u, 1u, 24, 0u)); /* std 2, 24(1) */
            if (r != 12u) emit32(ctx, ppc_x(31u, r, 12u, r, 444u, 0u));
            emit32(ctx, 0x7D8903A6u); /* mtctr 12 */
            emit32(ctx, 0x4E800421u); /* bctrl */
            emit32(ctx, ppc_ds(58u, 2u, 1u, 24, 0u)); /* ld 2, 24(1) */
            return true;
        }

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv = gp_num(ins->ops[0].u.preg);
            if (jt->min_val == 0) {
                emit32(ctx, ppc_x(31u, rv, 11u, rv, 444u, 0u));
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, ppc_d(14u, 11u, rv, (int32_t)(-jt->min_val)));
            } else {
                enc_li64(ctx, 12u, jt->min_val);
                emit32(ctx, ppc_x(31u, 11u, 12u, rv, 40u, 0u));
            }
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
                if (jt->num_entries <= 65535u) {
                    emit32(ctx, ppc_d(10u, 1u, 11u, (int32_t)jt->num_entries)); /* cmpldi 0, 11, n */
                } else {
                    enc_li64(ctx, 12u, (int64_t)jt->num_entries);
                    emit32(ctx, ppc_x(31u, 1u, 11u, 12u, 32u, 0u));
                }
                enc_bc_block(ctx, MCOND_GE, def_b);
            }
            enc_toc_addr(ctx, 12u, ctx->jt_syms[jt_id]);
            emit32(ctx, ppc_md(11u, 11u, 2u, 61u, 1u)); /* sldi 11, 11, 2 */
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 341u, 0u)); /* lwax 11, 12, 11 */
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 266u, 0u)); /* add 11, 12, 11 */
            emit32(ctx, ppc_x(31u, 11u, 9u, 0u, 467u, 0u));   /* mtctr 11 */
            emit32(ctx, 0x4E800420u); /* bctr */
            return true;
        }

        case MI_PPC_RET:  emit32(ctx, 0x4E800020u); return true;
        case MI_PPC_TRAP: emit32(ctx, 0x7FE00008u); return true;

        /* =================================================================
         * POWER8 128-bit VMX/VSX Vector SIMD Instructions (MI_VEC_*)
         * ================================================================= */
        case MI_VEC_LD: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t vd = 32u + d;
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (disp >= -32768 && disp <= 32767) {
                    emit32(ctx, ppc_d(50u, 0u, ra, (int32_t)disp)); /* lfd 0, disp(ra) */
                } else {
                    enc_li64(ctx, 0u, disp);
                    emit32(ctx, ppc_x(31u, 0u, ra, 0u, 599u, 0u)); /* lfdx 0, ra, 0 */
                }
                emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
            } else {
                if (disp == 0) {
                    emit32(ctx, ppc_xx1(vd, 0u, ra, 844u)); /* lxvd2x vd, 0, ra */
                } else {
                    enc_li64(ctx, 0u, disp);
                    emit32(ctx, ppc_xx1(vd, ra, 0u, 844u)); /* lxvd2x vd, ra, 0 */
                }
                if (!target->is_big_endian) {
                    emit32(ctx, ppc_xxpermdi(vd, vd, vd, 2u)); /* xxswapd vd, vd */
                }
            }
            return true;
        }

        case MI_VEC_ST: {
            uint32_t s = fp_num(ins->ops[0].u.preg);
            uint32_t vs = 32u + s;
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (target->is_big_endian) {
                    emit32(ctx, ppc_xx3(0u, vs, vs, 146u)); /* xxlor 0, vs, vs */
                } else {
                    emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); /* xxswapd 0, vs */
                }
                if (disp >= -32768 && disp <= 32767) {
                    emit32(ctx, ppc_d(54u, 0u, ra, (int32_t)disp)); /* stfd 0, disp(ra) */
                } else {
                    enc_li64(ctx, 0u, disp);
                    emit32(ctx, ppc_x(31u, 0u, ra, 0u, 727u, 0u)); /* stfdx 0, ra, 0 */
                }
            } else {
                uint32_t st_src = vs;
                if (!target->is_big_endian) {
                    emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); /* xxswapd 0, vs */
                    st_src = 0u;
                }
                if (disp == 0) {
                    emit32(ctx, ppc_xx1(st_src, 0u, ra, 972u)); /* stxvd2x st_src, 0, ra */
                } else {
                    enc_li64(ctx, 0u, disp);
                    emit32(ctx, ppc_xx1(st_src, ra, 0u, 972u)); /* stxvd2x st_src, ra, 0 */
                }
            }
            return true;
        }

        case MI_VEC_ZERO: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            emit32(ctx, ppc_vx(d, d, d, 1220u)); /* vxor d, d, d */
            return true;
        }

        case MI_VEC_SPLAT: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t vd = 32u + d;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (ins->aux_id == 1u) {
                uint32_t fs = fp_num(ins->ops[1].u.preg);
                if (eb == 8u) {
                    emit32(ctx, ppc_xxpermdi(vd, fs, fs, 0u));
                } else {
                    emit32(ctx, ppc_xx2(vd, fs, 267u)); /* xscvdpspn vd, fs */
                    emit32(ctx, ppc_vx(d, 0u, d, 652u)); /* vspltw d, d, 0 */
                }
            } else {
                uint32_t rs = gp_num(ins->ops[1].u.preg);
                if (eb == 8u) {
                    emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); /* mtvsrd vd, rs */
                    emit32(ctx, ppc_xxpermdi(vd, vd, vd, 0u));
                } else if (eb == 4u) {
                    emit32(ctx, ppc_xx1(vd, rs, 0u, 243u)); /* mtvsrwz vd, rs */
                    emit32(ctx, ppc_vx(d, 1u, d, 652u)); /* vspltw d, d, 1 */
                } else if (eb == 2u) {
                    emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); /* mtvsrd vd, rs */
                    emit32(ctx, ppc_vx(d, 3u, d, 588u)); /* vsplth d, d, 3 */
                } else {
                    emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); /* mtvsrd vd, rs */
                    emit32(ctx, ppc_vx(d, 7u, d, 524u)); /* vspltb d, d, 7 */
                }
            }
            return true;
        }

        case MI_VEC_EXTRACT: {
            uint32_t s = fp_num(ins->ops[1].u.preg);
            uint32_t vs = 32u + s;
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (ins->aux_id == 1u) {
                uint32_t fd = fp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    uint32_t dm = be ? ((lane & 1u) ? 3u : 0u) : ((lane & 1u) ? 0u : 3u);
                    emit32(ctx, ppc_xxpermdi(fd, vs, vs, dm));
                } else {
                    uint32_t be_w = be ? (lane & 3u) : (3u - (lane & 3u));
                    emit32(ctx, ppc_vx(0u, be_w, s, 652u)); /* vspltw 0, s, be_w */
                    emit32(ctx, ppc_xx2(fd, 32u, 331u)); /* xscvspdpn fd, 32 */
                }
            } else {
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    bool in_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                    if (in_dw0) {
                        emit32(ctx, ppc_xx1(vs, rd, 0u, 51u)); /* mfvsrd rd, vs */
                    } else {
                        emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); /* xxswapd 0, vs */
                        emit32(ctx, ppc_xx1(0u, rd, 0u, 51u)); /* mfvsrd rd, 0 */
                    }
                } else if (eb == 4u) {
                    uint32_t be_w = be ? (lane & 3u) : (3u - (lane & 3u));
                    emit32(ctx, ppc_vx(0u, be_w, s, 652u)); /* vspltw 0, s, be_w */
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 115u)); /* mfvsrwz rd, 32 */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 986u, 0u)); /* extsw */
                } else if (eb == 2u) {
                    uint32_t be_h = be ? (lane & 7u) : (7u - (lane & 7u));
                    emit32(ctx, ppc_vx(0u, be_h, s, 588u)); /* vsplth 0, s, be_h */
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 51u)); /* mfvsrd rd, 32 */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 922u, 0u)); /* extsh */
                    else                emit32(ctx, ppc_md(rd, rd, 0u, 48u, 0u)); /* rldicl rd, rd, 0, 48 */
                } else {
                    uint32_t be_b = be ? (lane & 15u) : (15u - (lane & 15u));
                    emit32(ctx, ppc_vx(0u, be_b, s, 524u)); /* vspltb 0, s, be_b */
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 51u)); /* mfvsrd rd, 32 */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u)); /* extsb */
                    else                emit32(ctx, ppc_md(rd, rd, 0u, 56u, 0u)); /* rldicl rd, rd, 0, 56 */
                }
            }
            return true;
        }

        case MI_VEC_INSERT: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = fp_num(ins->ops[1].u.preg);
            uint32_t vd = 32u + d;
            uint32_t vs = 32u + s;
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (eb == 8u) {
                uint32_t nv = 0u;
                if (ins->aux_id == 1u) {
                    nv = fp_num(ins->ops[2].u.preg);
                } else {
                    emit32(ctx, ppc_xx1(0u, gp_num(ins->ops[2].u.preg), 0u, 179u)); /* mtvsrd 0, rs */
                }
                bool put_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                if (!put_dw0) emit32(ctx, ppc_xxpermdi(vd, vs, nv, 0u));
                else          emit32(ctx, ppc_xxpermdi(vd, nv, vs, 1u));
            } else if (ins->aux_id == 1u) {
                uint32_t fs = fp_num(ins->ops[2].u.preg);
                emit32(ctx, ppc_xx2(32u, fs, 267u)); /* xscvdpspn 32, fs */
                emit32(ctx, ppc_vx(0u, 0u, 0u, 652u)); /* vspltw 0, 0, 0 */
                uint32_t le_w = be ? (3u - (lane & 3u)) : (lane & 3u);
                switch (le_w) {
                    case 0u:
                        emit32(ctx, ppc_xx3(0u, vs, 32u, 50u)); /* xxmrglw 0, vs, 32 */
                        emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 0u));
                        break;
                    case 1u:
                        emit32(ctx, ppc_xx3(0u, 32u, vs, 50u)); /* xxmrglw 0, 32, vs */
                        emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 1u));
                        break;
                    case 2u:
                        emit32(ctx, ppc_xx3(0u, vs, 32u, 18u)); /* xxmrghw 0, vs, 32 */
                        emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 1u));
                        break;
                    default:
                        emit32(ctx, ppc_xx3(0u, 32u, vs, 18u)); /* xxmrghw 0, 32, vs */
                        emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 3u));
                        break;
                }
            } else {
                uint32_t rs = gp_num(ins->ops[2].u.preg);
                uint32_t byte_pos = (lane * (uint32_t)eb) & 15u;
                uint32_t nbits = (uint32_t)eb * 8u;
                bool in_dw0 = be ? (byte_pos < 8u) : (byte_pos >= 8u);
                uint32_t sh, mb;
                if (be) {
                    mb = (byte_pos & 7u) * 8u;
                    sh = (64u - mb - nbits) & 63u;
                } else {
                    sh = (byte_pos & 7u) * 8u;
                    mb = 64u - sh - nbits;
                }
                if (!in_dw0) {
                    emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); /* xxswapd 0, vs */
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 51u)); /* mfvsrd 0, 0 */
                    emit32(ctx, ppc_md(rs, 0u, sh, mb, 3u)); /* rldimi 0, rs, sh, mb */
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u)); /* mtvsrd 0, 0 */
                    emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 0u));
                } else {
                    emit32(ctx, ppc_xx1(vs, 0u, 0u, 51u)); /* mfvsrd 0, vs */
                    emit32(ctx, ppc_md(rs, 0u, sh, mb, 3u)); /* rldimi 0, rs, sh, mb */
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u)); /* mtvsrd 0, 0 */
                    emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 1u));
                }
            }
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            uint64_t lo = (uint64_t)ins->ops[3].u.imm;
            uint64_t hi = (uint64_t)ins->ops[4].u.imm;
            uint64_t vm_dw0 = 0u, vm_dw1 = 0u;
            if (target->is_big_endian) {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    vm_dw0 |= (((lo >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                    vm_dw1 |= (((hi >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                }
            } else {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    uint64_t bh = 31u - ((hi >> (k * 8u)) & 31u);
                    uint64_t bl = 31u - ((lo >> (k * 8u)) & 31u);
                    vm_dw0 |= (bh << (k * 8u));
                    vm_dw1 |= (bl << (k * 8u));
                }
            }
            enc_li64(ctx, 0u, (int64_t)vm_dw0);
            emit32(ctx, ppc_xx1(32u, 0u, 0u, 179u)); /* mtvsrd 32, 0 */
            enc_li64(ctx, 0u, (int64_t)vm_dw1);
            emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u)); /* mtvsrd 0, 0 */
            emit32(ctx, ppc_xxpermdi(32u, 32u, 0u, 0u));
            if (target->is_big_endian) {
                emit32(ctx, ppc_va(d, a, b, 0u, 43u)); /* vperm d, a, b, 0 */
            } else {
                emit32(ctx, ppc_va(d, b, a, 0u, 43u)); /* vperm d, b, a, 0 */
            }
            return true;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t xo = (ins->op == MI_VEC_ADD)
                ? (eb == 1u ? 0u : eb == 2u ? 64u : eb == 4u ? 128u : 192u)
                : (eb == 1u ? 1024u : eb == 2u ? 1088u : eb == 4u ? 1152u : 1216u);
            emit32(ctx, ppc_vx(d, a, b, xo));
            return true;
        }

        case MI_VEC_NEG: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = fp_num(ins->ops[1].u.preg);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t xo = (eb == 1u ? 1024u : eb == 2u ? 1088u : eb == 4u ? 1152u : 1216u);
            emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); /* vxor 0, 0, 0 */
            emit32(ctx, ppc_vx(d, 0u, s, xo));
            return true;
        }

        case MI_VEC_MUL: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (eb == 4u) {
                emit32(ctx, ppc_vx(d, a, b, 137u)); /* vmuluwm */
            } else if (eb == 2u) {
                emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); /* vxor 0, 0, 0 */
                emit32(ctx, ppc_va(d, a, b, 0u, 34u)); /* vmladduhm */
            } else if (eb == 1u) {
                emit32(ctx, ppc_vx(0u, a, b, 520u)); /* vmuleub */
                emit32(ctx, ppc_vx(d, a, b, 8u)); /* vmuloub */
                emit32(ctx, ppc_vx(0u, 0u, d, 14u)); /* vpkuhum */
                emit32(ctx, ppc_xxpermdi(32u + d, 32u, 32u, 2u)); /* xxswapd vd, 32 */
                emit32(ctx, ppc_vx(d, 0u, d, 12u)); /* vmrghb */
            } else {
                uint32_t vd = 32u + d;
                uint32_t vb = 32u + b;
                emit32(ctx, ppc_xxsldwi(32u, vb, vb, 1u));
                emit32(ctx, ppc_vx(0u, a, 0u, 137u)); /* vmuluwm 0, a, 0 */
                emit32(ctx, ppc_xx3(0u, 32u, 32u, 146u)); /* xxlor 0, 32, 32 */
                emit32(ctx, ppc_xxsldwi(32u, vb, vb, 3u));
                emit32(ctx, ppc_vx(0u, a, 0u, 137u)); /* vmuluwm 0, a, 0 */
                emit32(ctx, ppc_xxsldwi(32u, 32u, 32u, 1u));
                emit32(ctx, ppc_vx(d, a, b, 136u)); /* vmulouw d, a, b */
                emit32(ctx, ppc_vx(0u, d, 0u, 128u)); /* vadduwm 0, d, 0 */
                emit32(ctx, ppc_vx(d, d, d, 1102u)); /* vpkudum d, d, d */
                emit32(ctx, ppc_xx1(vd, 0u, 0u, 51u)); /* mfvsrd 0, vd */
                emit32(ctx, ppc_xx3(vd, 0u, 0u, 146u)); /* xxlor vd, 0, 0 */
                emit32(ctx, ppc_vx(0u, 0u, d, 128u)); /* vadduwm 0, 0, d */
                emit32(ctx, ppc_xx1(vd, 0u, 0u, 179u)); /* mtvsrd vd, 0 */
                emit32(ctx, ppc_xx3(vd, vd, vd, 18u)); /* xxmrghw vd, vd, vd */
                emit32(ctx, ppc_vx(d, 0u, d, 1932u)); /* vmrgew d, 0, d */
            }
            return true;
        }

        case MI_VEC_AND: emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 1028u)); return true;
        case MI_VEC_OR:  emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 1156u)); return true;
        case MI_VEC_XOR: emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 1220u)); return true;

        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR: {
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t xo = (ins->op == MI_VEC_SHL)
                ? (eb == 1u ? 260u : eb == 2u ? 324u : eb == 4u ? 388u : 1476u)
                : (ins->op == MI_VEC_SHR)
                ? (eb == 1u ? 516u : eb == 2u ? 580u : eb == 4u ? 644u : 1732u)
                : (eb == 1u ? 772u : eb == 2u ? 836u : eb == 4u ? 900u : 964u);
            emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), xo));
            return true;
        }

        case MI_VEC_CMP: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            MCond cc = ins->ops[3].u.cond;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t eq = (eb == 1u ? 6u   : eb == 2u ? 70u  : eb == 4u ? 134u : 199u);
            uint32_t gs = (eb == 1u ? 774u : eb == 2u ? 838u : eb == 4u ? 902u : 967u);
            uint32_t gu = (eb == 1u ? 518u : eb == 2u ? 582u : eb == 4u ? 646u : 711u);
            switch (cc) {
                case MCOND_EQ: emit32(ctx, ppc_vx(d, a, b, eq)); break;
                case MCOND_NE: emit32(ctx, ppc_vx(d, a, b, eq)); emit32(ctx, ppc_vx(d, d, d, 1284u)); break;
                case MCOND_GT: emit32(ctx, ppc_vx(d, a, b, gs)); break;
                case MCOND_LT: case MCOND_MI: emit32(ctx, ppc_vx(d, b, a, gs)); break;
                case MCOND_GE: case MCOND_PL: emit32(ctx, ppc_vx(d, b, a, gs)); emit32(ctx, ppc_vx(d, d, d, 1284u)); break;
                case MCOND_LE: emit32(ctx, ppc_vx(d, a, b, gs)); emit32(ctx, ppc_vx(d, d, d, 1284u)); break;
                case MCOND_HI: emit32(ctx, ppc_vx(d, a, b, gu)); break;
                case MCOND_CC: emit32(ctx, ppc_vx(d, b, a, gu)); break;
                case MCOND_CS: emit32(ctx, ppc_vx(d, b, a, gu)); emit32(ctx, ppc_vx(d, d, d, 1284u)); break;
                case MCOND_LS: emit32(ctx, ppc_vx(d, a, b, gu)); emit32(ctx, ppc_vx(d, d, d, 1284u)); break;
                case MCOND_VS: case MCOND_VC: case MCOND_P: case MCOND_NP:
                    emit32(ctx, ppc_vx(d, a, b, eq)); break;
            }
            return true;
        }

        case MI_VEC_SELECT: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg);
            uint32_t vm = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t vt = 32u + fp_num(ins->ops[2].u.preg);
            uint32_t vf = 32u + fp_num(ins->ops[3].u.preg);
            emit32(ctx, ppc_xx4(vd, vf, vt, vm));
            return true;
        }

        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV: {
            bool dp = (ins->arr == MARR_2D);
            uint32_t xo = (ins->op == MI_VEC_FADD) ? (dp ? 96u  : 64u)
                        : (ins->op == MI_VEC_FSUB) ? (dp ? 104u : 72u)
                        : (ins->op == MI_VEC_FMUL) ? (dp ? 112u : 80u)
                                                   : (dp ? 120u : 88u);
            emit32(ctx, ppc_xx3(32u + fp_num(ins->ops[0].u.preg),
                                32u + fp_num(ins->ops[1].u.preg),
                                32u + fp_num(ins->ops[2].u.preg), xo));
            return true;
        }

        case MI_VEC_FMA: {
            bool dp = (ins->arr == MARR_2D);
            emit32(ctx, ppc_xx3(32u + fp_num(ins->ops[0].u.preg),
                                32u + fp_num(ins->ops[1].u.preg),
                                32u + fp_num(ins->ops[2].u.preg),
                                dp ? 97u : 65u)); /* xvmaddadp / xvmaddasp */
            return true;
        }

        case MI_VEC_FNEG: case MI_VEC_FABS: case MI_VEC_FSQRT: {
            bool dp = (ins->arr == MARR_2D);
            uint32_t xo = (ins->op == MI_VEC_FNEG) ? (dp ? 505u : 441u)
                        : (ins->op == MI_VEC_FABS) ? (dp ? 473u : 409u)
                                                   : (dp ? 203u : 139u);
            emit32(ctx, ppc_xx2(32u + fp_num(ins->ops[0].u.preg),
                                32u + fp_num(ins->ops[1].u.preg), xo));
            return true;
        }

        case MI_VEC_FCMP: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg);
            uint32_t va = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t vb = 32u + fp_num(ins->ops[2].u.preg);
            MCond cc = ins->ops[3].u.cond;
            bool unord = (ins->aux_id != 0u);
            bool dp = (ins->arr == MARR_2D);
            uint32_t eq = dp ? 99u  : 67u;
            uint32_t gt = dp ? 107u : 75u;
            uint32_t ge = dp ? 115u : 83u;
            if (!unord) {
                switch ((unsigned)cc) {
                    case MCOND_EQ: emit32(ctx, ppc_xx3(vd, va, vb, eq)); break;
                    case MCOND_GT: emit32(ctx, ppc_xx3(vd, va, vb, gt)); break;
                    case MCOND_GE: emit32(ctx, ppc_xx3(vd, va, vb, ge)); break;
                    case MCOND_LT: emit32(ctx, ppc_xx3(vd, vb, va, gt)); break;
                    case MCOND_LE: emit32(ctx, ppc_xx3(vd, vb, va, ge)); break;
                    default: /* ONE */
                        emit32(ctx, ppc_xx3(0u, va, vb, gt));
                        emit32(ctx, ppc_xx3(vd, vb, va, gt));
                        emit32(ctx, ppc_xx3(vd, vd, 0u, 146u)); /* xxlor */
                        break;
                }
            } else {
                switch ((unsigned)cc) {
                    case MCOND_NE: emit32(ctx, ppc_xx3(vd, va, vb, eq)); emit32(ctx, ppc_xx3(vd, vd, vd, 162u)); break;
                    case MCOND_LT: emit32(ctx, ppc_xx3(vd, va, vb, ge)); emit32(ctx, ppc_xx3(vd, vd, vd, 162u)); break;
                    case MCOND_LE: emit32(ctx, ppc_xx3(vd, va, vb, gt)); emit32(ctx, ppc_xx3(vd, vd, vd, 162u)); break;
                    case MCOND_GT: emit32(ctx, ppc_xx3(vd, vb, va, ge)); emit32(ctx, ppc_xx3(vd, vd, vd, 162u)); break;
                    case MCOND_GE: emit32(ctx, ppc_xx3(vd, vb, va, gt)); emit32(ctx, ppc_xx3(vd, vd, vd, 162u)); break;
                    default: /* UEQ */
                        emit32(ctx, ppc_xx3(0u, va, vb, gt));
                        emit32(ctx, ppc_xx3(vd, vb, va, gt));
                        emit32(ctx, ppc_xx3(vd, vd, 0u, 162u)); /* xxlnor */
                        break;
                }
            }
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = fp_num(ins->ops[1].u.preg);
            uint32_t vd = 32u + d;
            uint32_t vs = 32u + s;
            bool be = target->is_big_endian;
            switch ((PirVecCvtKind)ins->aux_id) {
                case PIR_VCVT_SEXT_B2H:   emit32(ctx, ppc_vx(d, 0u, s, be ? 526u : 654u)); break;
                case PIR_VCVT_SEXT_H2W:   emit32(ctx, ppc_vx(d, 0u, s, be ? 590u : 718u)); break;
                case PIR_VCVT_SEXT_W2D:   emit32(ctx, ppc_vx(d, 0u, s, be ? 1614u : 1742u)); break;
                case PIR_VCVT_ZEXT_B2H:   emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); emit32(ctx, ppc_vx(d, 0u, s, be ? 12u : 268u)); break;
                case PIR_VCVT_ZEXT_H2W:   emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); emit32(ctx, ppc_vx(d, 0u, s, be ? 76u : 332u)); break;
                case PIR_VCVT_ZEXT_W2D:   emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); emit32(ctx, ppc_vx(d, 0u, s, be ? 140u : 396u)); break;
                case PIR_VCVT_TRUNC_H2B:  emit32(ctx, ppc_vx(d, s, s, 14u)); break;
                case PIR_VCVT_TRUNC_W2H:  emit32(ctx, ppc_vx(d, s, s, 78u)); break;
                case PIR_VCVT_TRUNC_D2W:  emit32(ctx, ppc_vx(d, s, s, 1102u)); break;
                case PIR_VCVT_SITOFP_W2S: emit32(ctx, ppc_xx2(vd, vs, 184u)); break;
                case PIR_VCVT_UITOFP_W2S: emit32(ctx, ppc_xx2(vd, vs, 168u)); break;
                case PIR_VCVT_SITOFP_D2D: emit32(ctx, ppc_xx2(vd, vs, 504u)); break;
                case PIR_VCVT_UITOFP_D2D: emit32(ctx, ppc_xx2(vd, vs, 488u)); break;
                case PIR_VCVT_FPTOSI_S2W: emit32(ctx, ppc_xx2(vd, vs, 152u)); break;
                case PIR_VCVT_FPTOUI_S2W: emit32(ctx, ppc_xx2(vd, vs, 136u)); break;
                case PIR_VCVT_FPTOSI_D2D: emit32(ctx, ppc_xx2(vd, vs, 472u)); break;
                case PIR_VCVT_FPTOUI_D2D: emit32(ctx, ppc_xx2(vd, vs, 456u)); break;
                case PIR_VCVT_FPEXT_S2D:
                    emit32(ctx, ppc_xx3(0u, vs, vs, be ? 18u : 50u)); /* xxmrghw / xxmrglw 0, vs, vs */
                    emit32(ctx, ppc_xx2(vd, 0u, 457u)); /* xvcvspdp vd, 0 */
                    break;
                case PIR_VCVT_FPTRUNC_D2S:
                    emit32(ctx, ppc_xx2(0u, vs, 393u)); /* xvcvdpsp 0, vs */
                    emit32(ctx, ppc_xxsldwi(32u, 0u, 0u, 2u));
                    emit32(ctx, ppc_xx3(0u, 0u, 32u, 18u)); /* xxmrghw 0, 0, 32 */
                    emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
                    break;
                case PIR_VCVT_NONE:
                    break;
            }
            return true;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg);
            uint32_t rlo = gp_num(ins->ops[1].u.preg);
            if (ins->op_count >= 3u) {
                uint32_t rhi = gp_num(ins->ops[2].u.preg);
                if (target->is_big_endian) {
                    emit32(ctx, ppc_xx1(vd, rlo, 0u, 179u)); /* mtvsrd vd, rlo */
                    emit32(ctx, ppc_xx1(0u, rhi, 0u, 179u)); /* mtvsrd 0, rhi */
                } else {
                    emit32(ctx, ppc_xx1(vd, rhi, 0u, 179u)); /* mtvsrd vd, rhi */
                    emit32(ctx, ppc_xx1(0u, rlo, 0u, 179u)); /* mtvsrd 0, rlo */
                }
                emit32(ctx, ppc_xxpermdi(vd, vd, 0u, 0u));
            } else {
                emit32(ctx, ppc_xx1(0u, rlo, 0u, 179u)); /* mtvsrd 0, rlo */
                emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
            }
            return true;
        }

        case MI_VEC_TO_GP: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t vs = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t widx = (uint32_t)ins->ops[2].u.imm;
            bool in_dw0 = target->is_big_endian ? ((widx & 1u) == 0u) : ((widx & 1u) != 0u);
            if (in_dw0) {
                emit32(ctx, ppc_xx1(vs, rd, 0u, 51u)); /* mfvsrd rd, vs */
            } else {
                emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); /* xxswapd 0, vs */
                emit32(ctx, ppc_xx1(0u, rd, 0u, 51u)); /* mfvsrd rd, 0 */
            }
            return true;
        }

        default:
            return false;
    }
}

static PirObjSymBind ppc64_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool ppc64_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool ppc64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->fix_len    = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MOpcode op = blk->insts.data[j].op;
            if (op == MI_PPC_ATOMIC_CAS) total_words += 30u;
            else if (op == MI_PPC_ATOMIC_RMW) total_words += 24u;
            else if (op == MI_PPC_SWITCH_TBL) total_words += 22u;
            else if (op >= MI_VEC_LD && op <= MI_VEC_TO_GP) total_words += 16u;
            else total_words += 5u;
        }
    }
    ctx->need_branch_relax = (total_words > 6000u);

    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
    for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
        char jn[64];
        snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
        ctx->jt_syms[j] = pir_obj_find_or_add_sym(ctx->obj, jn, true);
    }

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    for (uint32_t b = 0u; b + 1u < mf->blocks.len; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        MOpcode last_op = MI_NOP;
        for (uint32_t j = blk->insts.len; j > 0u; --j) {
            if (blk->insts.data[j - 1u].op != MI_NOP) {
                last_op = blk->insts.data[j - 1u].op;
                break;
            }
        }
        bool ends_uncond = (last_op == MI_PPC_B || last_op == MI_PPC_RET ||
                            last_op == MI_PPC_TRAP || last_op == MI_PPC_SWITCH_TBL);
        if (!ends_uncond && blk_skip && blk_skip[b + 1u]) {
            blk_skip[b + 1u] = false;
        }
    }
    ctx->blk_redir = blk_redir;

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 16u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, ppc64_bind(fn->linkage), PIR_SYM_FUNC);
    pir_obj_set_sym_other(ctx->obj, fn_sym, STO_PPC64_LOCAL_8);

    /* ELFv2 Global Entry Point (GEP) -> Local Entry Point (LEP = GEP + 8) */
    uint32_t toc_sym = pir_obj_find_or_add_sym(ctx->obj, ".TOC.", true);
    uint64_t roff = reloc16_off(ctx);
    uint64_t g0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, 2u, 12u, 0)); /* addis 2, 12, .TOC.-GEP@ha */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, g0 + roff, toc_sym, R_PPC64_REL16_HA, (int64_t)roff);
    uint64_t g1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, 2u, 2u, 0));  /* addi 2, 2, .TOC.-GEP@l */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, g1 + roff, toc_sym, R_PPC64_REL16_LO, 4 + (int64_t)roff);

    uint64_t body_start         = cur_pos(ctx);
    uint32_t cur_sec_reloc_snap = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            ctx->obj->secs[ctx->cur_sec].len       = body_start;
            ctx->obj->secs[ctx->cur_sec].reloc_len = cur_sec_reloc_snap;
            ctx->need_branch_relax                 = true;
        }
        ctx->fix_len = 0u;
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (blk_skip && blk_skip[b]) continue;
            blk_off[b] = cur_pos(ctx);
            uint32_t next_live = UINT32_MAX;
            for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
                if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
            }
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PPC_B && j + 1u == blk->insts.len &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

        for (uint32_t j = 0u; j < ctx->jt_count && ok; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
            uint64_t jt_base = cur_pos(ctx);
            char jn[64];
            snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
            pir_obj_define_sym(ctx->obj, jn, true, ctx->cur_sec, jt_base,
                               (uint64_t)jt->num_entries * 4u, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                emit32(ctx, 0u);
                add_fixup(ctx, PPC64_FIX_JT_ENTRY, ep, redir_blk(ctx, jt->targets[k]), jt_base);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const Ppc64Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            if (fx->kind == PPC64_FIX_B24) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -33554432 || delta > 33554428 || (delta & 3) != 0) {
                    ok = false;
                    break;
                }
                patch32(ctx, fx->pos, ppc_i((int32_t)delta, false));
            } else if (fx->kind == PPC64_FIX_BC14) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -32768 || delta > 32764 || (delta & 3) != 0) {
                    if (!ctx->need_branch_relax && attempt == 0) {
                        need_retry = true;
                        break;
                    }
                    ok = false;
                    break;
                }
                uint32_t orig = read32(ctx, fx->pos);
                patch32(ctx, fx->pos, (orig & 0xFFFF0003u) | ((uint32_t)(int32_t)delta & 0xFFFCu));
            } else if (fx->kind == PPC64_FIX_JT_ENTRY) {
                int32_t delta = (int32_t)((int64_t)dst - (int64_t)fx->jt_base);
                patch32(ctx, fx->pos, (uint32_t)delta);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool ppc64_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool ppc64_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    pir_const_pool_free(&ctx->cpool);
    free(ctx->cpool_syms);
    ctx->cpool_syms     = NULL;
    ctx->cpool_syms_cap = 0u;
    return true;
}

void pir_ppc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)calloc(1u, sizeof(Ppc64EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = ppc64_obj_emit_header;
    em->emit_function      = ppc64_obj_emit_function;
    em->emit_globals       = ppc64_obj_emit_globals;
    em->emit_module_footer = ppc64_obj_emit_footer;
}

/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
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
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    uint32_t             local_seq;
    Ppc64Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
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

static void enc_toc_addr(Ppc64EncCtx *ctx, uint32_t rd, uint32_t sym) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, rd, 2u, 0)); /* addis rd, 2, sym@toc@ha */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_PPC64_TOC16_HA, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, rd, rd, 0)); /* addi rd, rd, sym@toc@l */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_PPC64_TOC16_LO, 0);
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
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, ppc_d(15u, rd, 13u, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_PPC64_TPREL16_HA, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, ppc_d(14u, rd, rd, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_PPC64_TPREL16_LO, 0);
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
        case MI_PPC_AND:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 28u, 0u)); return true;
        case MI_PPC_OR:   emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 444u, 0u)); return true;
        case MI_PPC_XOR:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 316u, 0u)); return true;
        case MI_PPC_NOR:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), 124u, 0u)); return true;
        case MI_PPC_SLW:  emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), ins->width == 8u ? 27u : 24u, 0u)); return true;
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
            if (d != s) emit32(ctx, ppc_x(63u, d, 0u, s, 72u, 0u));
            return true;
        }

        case MI_PPC_LOAD_IMM_FP: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro, 8u);
            uint64_t co = ctx->obj->secs[ro].len;
            char cn[64];
            snprintf(cn, sizeof(cn), ".LFC_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
            uint32_t csym = pir_obj_define_sym(ctx->obj, cn, true, ro, co, ins->width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            if (ins->width == 4u) pir_obj_emit_u32(ctx->obj, ro, (uint32_t)bits);
            else                  pir_obj_emit_u64(ctx->obj, ro, bits);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 2u, 0));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, csym, R_PPC64_TOC16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d(ins->width == 4u ? 48u : 50u, fd, 12u, 0));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, csym, R_PPC64_TOC16_LO, 0);
            return true;
        }

        case MI_PPC_FADD: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 21u)); return true;
        case MI_PPC_FSUB: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 20u)); return true;
        case MI_PPC_FMUL: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), 0u, fp_num(ins->ops[2].u.preg), 25u)); return true;
        case MI_PPC_FDIV: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg), 0u, 18u)); return true;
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
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            if (jt->min_val == 0) {
                emit32(ctx, ppc_x(31u, rv, 11u, rv, 444u, 0u));
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, ppc_d(14u, 11u, rv, (int32_t)(-jt->min_val)));
            } else {
                enc_li64(ctx, 12u, jt->min_val);
                emit32(ctx, ppc_x(31u, 11u, 12u, rv, 40u, 0u));
            }
            if (jt->num_entries <= 65535u) {
                emit32(ctx, ppc_d(10u, 1u, 11u, (int32_t)jt->num_entries)); /* cmpldi 0, 11, n */
            } else {
                enc_li64(ctx, 12u, (int64_t)jt->num_entries);
                emit32(ctx, ppc_x(31u, 1u, 11u, 12u, 32u, 0u));
            }
            enc_bc_block(ctx, MCOND_GE, def_b);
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
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MOpcode op = blk->insts.data[j].op;
            if (op == MI_PPC_ATOMIC_CAS) total_words += 26u;
            else if (op == MI_PPC_ATOMIC_RMW) total_words += 24u;
            else if (op == MI_PPC_SWITCH_TBL) total_words += 22u;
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
    uint64_t g0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, 2u, 12u, 0)); /* addis 2, 12, .TOC.-GEP@ha */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, g0, toc_sym, R_PPC64_REL16_HA, 0);
    uint64_t g1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, 2u, 2u, 0));  /* addi 2, 2, .TOC.-GEP@l */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, g1, toc_sym, R_PPC64_REL16_LO, 4);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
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
